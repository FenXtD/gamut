// SPDX-License-Identifier: Apache-2.0
// MIMIC Human heritage generator (ADR-0792): whole plausible people from a mix of ancestral regions.
//
// Each heritage is a population-average starting point, not a type: face-shape offsets from the
// MHR mean, an adult height, limb proportions, a skin tone and warmth range, iris and hair colour
// palettes and a hair texture distribution. The offsets are moderate (|v| <= 0.7 of a control's
// realistic range) and every person keeps the full individual variation of random() on top,
// because inter-individual variation within a population exceeds the differences between
// population means for every one of these traits.
//
// Sources for the averages (no data is copied, only rounded directions and magnitudes):
//  - Farkas L.G. et al. (2005), "International anthropometric study of facial morphology in various
//    ethnic groups/races", J. Craniofacial Surgery 16(4): nose width and protrusion, intercanthal
//    width, lip heights, face width relative to North American White norms.
//  - NCD Risk Factor Collaboration (2016), "A century of trends in adult human height", eLife 5:
//    regional adult height means for the 1996 birth cohort (rounded to the region).
//  - Jablonski N.G. and Chaplin G. (2000), "The evolution of human skin coloration", J. Human
//    Evolution 39: skin reflectance ranges by region (mapped onto SkinLook::tone).
//  - Bogin B. and Varela-Silva M.I. (2010), "Leg length, body proportion, and health", Int. J.
//    Environ. Res. Public Health 7: relative leg length (sitting height ratio) by region.
//  - Loussouarn G. et al. (2007), "Worldwide diversity of hair curliness", Int. J. Dermatology 46:
//    the share of straight, wavy, curly and tightly curled hair by region.
#include "gamut/anatomy/mimic.hpp"
#include "gamut/core/charconv.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <string>
#include <system_error>

namespace gamut::anatomy::mimic {

namespace {

using F = FaceShape;
struct FaceValue {
    FaceShape shape{F::NoseWidth};
    float v{0};
};
// Hair texture classes (Loussouarn's curl types I-II, III-IV, V-VI, VII-VIII).
enum Texture : std::uint8_t { Straight, Wavy, Curly, Coily, kTextureCount };
// Palettes as in random_look (ADR-0632). Iris: dark brown, brown, hazel, green, blue, grey.
// Hair: black, dark brown, brown, light brown, blonde, red.
constexpr std::array<std::array<float, 3>, 6> kIris{{{0.10f, 0.05f, 0.02f},
                                                     {0.25f, 0.14f, 0.06f},
                                                     {0.28f, 0.21f, 0.08f},
                                                     {0.16f, 0.22f, 0.10f},
                                                     {0.18f, 0.28f, 0.42f},
                                                     {0.27f, 0.29f, 0.31f}}};
constexpr std::array<std::array<float, 3>, 6> kHair{{{0.018f, 0.015f, 0.014f},
                                                     {0.045f, 0.032f, 0.024f},
                                                     {0.09f, 0.06f, 0.045f},
                                                     {0.18f, 0.12f, 0.07f},
                                                     {0.42f, 0.30f, 0.16f},
                                                     {0.30f, 0.10f, 0.04f}}};

struct Recipe {
    HeritageInfo info;
    std::array<FaceValue, 16> face; // unused slots are {NoseWidth, 0}
    float tone_lo, tone_hi;         // SkinLook::tone range
    float warmth_lo, warmth_hi;     // SkinLook::warmth range
    std::array<float, 6> iris;      // palette weights
    std::array<float, 6> hair;
    std::array<float, kTextureCount> texture;
    float freckles;     // how often freckles appear relative to random_look's light-skin rate
    float brows;        // brow density offset (BrowShape::density)
    float beard;        // facial hair likelihood and density factor
    float inside_leg;   // Slider::InsideLeg (cm at the mean body): relative leg length
    float torso;        // Slider::TorsoLength (cm)
    float fullness;     // Slider::Fullness offset
    float frame;        // Slider::Frame offset (skeletal robustness)
};

// clang-format off
constexpr Recipe kRecipes[kHeritageCount] = {
    {{"west_african", "West African", "Africa", 170.0f, 158.0f},
     {{{F::NoseWidth, 0.7f}, {F::NoseBridge, -0.45f}, {F::NoseProjection, -0.3f}, {F::NostrilFlare, 0.5f},
       {F::NoseTip, 0.2f}, {F::UpperLip, 0.65f}, {F::LowerLip, 0.7f}, {F::MouthWidth, 0.3f}, {F::EyeDepth, -0.15f},
       {F::BrowRidge, -0.1f}, {F::Forehead, 0.2f}, {F::CheekFullness, 0.1f}, {F::ChinProjection, -0.15f}}},
     0.70f, 0.95f, 0.40f, 0.65f, {0.8f, 0.2f, 0, 0, 0, 0}, {0.85f, 0.15f, 0, 0, 0, 0}, {0.0f, 0.02f, 0.13f, 0.85f},
     0.0f, 0.0f, 0.9f, 2.5f, -1.0f, 0.0f, 0.0f},
    {{"east_african", "East African", "Africa", 170.0f, 158.0f},
     {{{F::NoseWidth, 0.25f}, {F::NoseBridge, 0.1f}, {F::NoseProjection, 0.05f}, {F::UpperLip, 0.45f},
       {F::LowerLip, 0.5f}, {F::JawWidth, -0.3f}, {F::ChinWidth, -0.2f}, {F::Cheekbones, 0.3f},
       {F::CheekFullness, -0.2f}, {F::CheekHollow, 0.2f}, {F::EyeDepth, 0.05f}, {F::Forehead, 0.2f}, {F::EyeSize, 0.15f}}},
     0.68f, 0.95f, 0.45f, 0.70f, {0.8f, 0.2f, 0, 0, 0, 0}, {0.85f, 0.15f, 0, 0, 0, 0}, {0.0f, 0.05f, 0.25f, 0.7f},
     0.0f, 0.0f, 0.6f, 3.5f, -1.5f, -0.2f, -0.1f},
    {{"southern_african", "Southern African", "Africa", 168.0f, 158.0f},
     {{{F::NoseWidth, 0.7f}, {F::NoseBridge, -0.5f}, {F::NoseProjection, -0.35f}, {F::NostrilFlare, 0.45f},
       {F::UpperLip, 0.55f}, {F::LowerLip, 0.6f}, {F::Cheekbones, 0.35f}, {F::EyeDepth, -0.2f}, {F::EyeSpacing, 0.2f},
       {F::Forehead, 0.25f}, {F::BrowRidge, -0.15f}}},
     0.55f, 0.92f, 0.45f, 0.75f, {0.8f, 0.2f, 0, 0, 0, 0}, {0.85f, 0.15f, 0, 0, 0, 0}, {0.0f, 0.02f, 0.13f, 0.85f},
     0.0f, 0.0f, 0.6f, 1.5f, -0.5f, 0.0f, 0.0f},
    {{"north_african", "North African", "Africa", 173.0f, 160.0f},
     {{{F::NoseBridge, 0.35f}, {F::NoseProjection, 0.35f}, {F::NoseHump, 0.3f}, {F::NoseLength, 0.2f},
       {F::NoseWidth, 0.05f}, {F::EyeDepth, 0.3f}, {F::BrowRidge, 0.2f}, {F::UpperLip, 0.1f}, {F::LowerLip, 0.15f},
       {F::Cheekbones, 0.1f}}},
     0.28f, 0.62f, 0.55f, 0.80f, {0.55f, 0.3f, 0.1f, 0.03f, 0.01f, 0.01f}, {0.55f, 0.4f, 0.05f, 0, 0, 0},
     {0.4f, 0.35f, 0.2f, 0.05f}, 0.15f, 0.15f, 1.1f, 0.0f, 0.0f, 0.0f, 0.0f},
    {{"northern_european", "Northern European", "Europe", 181.0f, 167.0f},
     {{{F::NoseWidth, -0.4f}, {F::NoseProjection, 0.4f}, {F::NoseBridge, 0.4f}, {F::NoseLength, 0.15f},
       {F::UpperLip, -0.35f}, {F::LowerLip, -0.2f}, {F::EyeDepth, 0.4f}, {F::BrowRidge, 0.35f}, {F::LidFold, -0.25f},
       {F::ChinProjection, 0.3f}, {F::JawWidth, 0.1f}, {F::Forehead, -0.1f}}},
     0.02f, 0.22f, 0.15f, 0.45f, {0.05f, 0.12f, 0.1f, 0.13f, 0.42f, 0.18f}, {0.02f, 0.15f, 0.28f, 0.25f, 0.24f, 0.06f},
     {0.7f, 0.25f, 0.05f, 0.0f}, 1.2f, 0.0f, 1.1f, 1.0f, 0.0f, 0.0f, 0.1f},
    {{"eastern_european", "Eastern European", "Europe", 179.0f, 166.0f},
     {{{F::Cheekbones, 0.35f}, {F::NoseBridge, 0.2f}, {F::NoseProjection, 0.2f}, {F::NoseWidth, -0.1f},
       {F::NoseTip, 0.15f}, {F::EyeDepth, 0.25f}, {F::BrowRidge, 0.25f}, {F::JawWidth, 0.25f}, {F::LidFold, -0.1f},
       {F::UpperLip, -0.2f}, {F::LowerLip, -0.05f}, {F::Forehead, -0.1f}}},
     0.04f, 0.25f, 0.20f, 0.50f, {0.1f, 0.15f, 0.12f, 0.15f, 0.3f, 0.18f}, {0.04f, 0.25f, 0.35f, 0.2f, 0.14f, 0.02f},
     {0.75f, 0.2f, 0.05f, 0.0f}, 0.8f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.1f},
    {{"southern_european", "Southern European", "Europe", 176.0f, 164.0f},
     {{{F::NoseBridge, 0.4f}, {F::NoseProjection, 0.3f}, {F::NoseHump, 0.25f}, {F::NoseWidth, -0.1f},
       {F::EyeDepth, 0.3f}, {F::BrowRidge, 0.3f}, {F::UpperLip, 0.05f}, {F::LowerLip, 0.15f}, {F::JawWidth, 0.1f},
       {F::ChinProjection, 0.15f}}},
     0.14f, 0.40f, 0.45f, 0.70f, {0.35f, 0.35f, 0.15f, 0.08f, 0.05f, 0.02f}, {0.3f, 0.45f, 0.18f, 0.05f, 0.02f, 0},
     {0.5f, 0.35f, 0.15f, 0.0f}, 0.3f, 0.1f, 1.15f, 0.0f, 0.0f, 0.0f, 0.0f},
    {{"middle_eastern", "Middle Eastern", "Asia", 173.0f, 160.0f},
     {{{F::NoseProjection, 0.5f}, {F::NoseBridge, 0.5f}, {F::NoseHump, 0.4f}, {F::NoseLength, 0.3f},
       {F::NoseTip, -0.3f}, {F::EyeDepth, 0.4f}, {F::BrowRidge, 0.35f}, {F::UpperLip, 0.1f}, {F::LowerLip, 0.2f},
       {F::Cheekbones, 0.05f}, {F::JawWidth, 0.1f}}},
     0.24f, 0.55f, 0.55f, 0.80f, {0.6f, 0.28f, 0.08f, 0.02f, 0.01f, 0.01f}, {0.6f, 0.35f, 0.05f, 0, 0, 0},
     {0.4f, 0.4f, 0.18f, 0.02f}, 0.1f, 0.25f, 1.3f, 0.0f, 0.0f, 0.0f, 0.0f},
    {{"south_asian", "South Asian", "Asia", 167.0f, 155.0f},
     {{{F::NoseBridge, 0.15f}, {F::NoseWidth, 0.15f}, {F::NoseProjection, 0.15f}, {F::NoseTip, -0.1f},
       {F::EyeDepth, 0.2f}, {F::EyeSize, 0.2f}, {F::UpperLip, 0.25f}, {F::LowerLip, 0.3f}, {F::CheekFullness, 0.15f},
       {F::ChinProjection, -0.15f}, {F::LidFold, -0.05f}, {F::BrowRidge, 0.1f}}},
     0.40f, 0.82f, 0.55f, 0.85f, {0.8f, 0.15f, 0.04f, 0.01f, 0, 0}, {0.75f, 0.23f, 0.02f, 0, 0, 0},
     {0.55f, 0.35f, 0.1f, 0.0f}, 0.0f, 0.2f, 1.1f, -0.5f, 0.0f, 0.0f, -0.1f},
    {{"central_asian", "Central Asian", "Asia", 172.0f, 160.0f},
     {{{F::LidFold, 0.4f}, {F::Cheekbones, 0.5f}, {F::JawWidth, 0.3f}, {F::NoseBridge, -0.15f}, {F::NoseWidth, 0.1f},
       {F::EyeDepth, -0.2f}, {F::BrowRidge, -0.15f}, {F::EyeTilt, 0.15f}, {F::EyeOpen, -0.1f}, {F::EyeSpacing, 0.15f}}},
     0.12f, 0.40f, 0.50f, 0.75f, {0.6f, 0.25f, 0.08f, 0.04f, 0.02f, 0.01f}, {0.6f, 0.35f, 0.05f, 0, 0, 0},
     {0.85f, 0.13f, 0.02f, 0.0f}, 0.05f, 0.0f, 0.7f, -0.5f, 0.5f, 0.0f, 0.1f},
    {{"east_asian", "East Asian", "Asia", 172.0f, 160.0f},
     {{{F::LidFold, 0.7f}, {F::NoseBridge, -0.6f}, {F::NoseProjection, -0.4f}, {F::NoseWidth, 0.2f}, {F::NoseTip, 0.1f},
       {F::Cheekbones, 0.45f}, {F::JawWidth, 0.3f}, {F::EyeDepth, -0.5f}, {F::BrowRidge, -0.5f}, {F::EyeTilt, 0.3f},
       {F::EyeSpacing, 0.3f}, {F::EyeOpen, -0.25f}, {F::ChinProjection, -0.2f}, {F::Forehead, 0.2f}, {F::UpperLip, 0.1f}}},
     0.10f, 0.35f, 0.55f, 0.80f, {0.85f, 0.15f, 0, 0, 0, 0}, {0.85f, 0.15f, 0, 0, 0, 0}, {0.9f, 0.08f, 0.02f, 0.0f},
     0.05f, -0.15f, 0.45f, -1.5f, 1.0f, 0.0f, 0.0f},
    {{"southeast_asian", "Southeast Asian", "Asia", 165.0f, 154.0f},
     {{{F::LidFold, 0.45f}, {F::NoseBridge, -0.5f}, {F::NoseWidth, 0.45f}, {F::NostrilFlare, 0.35f},
       {F::NoseProjection, -0.3f}, {F::UpperLip, 0.35f}, {F::LowerLip, 0.3f}, {F::Cheekbones, 0.3f}, {F::EyeDepth, -0.3f},
       {F::BrowRidge, -0.3f}, {F::EyeSpacing, 0.2f}, {F::EyeTilt, 0.15f}, {F::Forehead, 0.15f}}},
     0.35f, 0.65f, 0.60f, 0.85f, {0.85f, 0.15f, 0, 0, 0, 0}, {0.85f, 0.15f, 0, 0, 0, 0}, {0.8f, 0.15f, 0.05f, 0.0f},
     0.0f, -0.1f, 0.5f, -1.0f, 0.5f, 0.0f, -0.1f},
    {{"indigenous_american", "Indigenous American", "Americas", 167.0f, 154.0f},
     {{{F::Cheekbones, 0.6f}, {F::JawWidth, 0.3f}, {F::LidFold, 0.3f}, {F::NoseBridge, 0.25f}, {F::NoseHump, 0.2f},
       {F::NoseWidth, 0.2f}, {F::EyeDepth, -0.2f}, {F::BrowRidge, -0.05f}, {F::EyeTilt, 0.1f}, {F::ChinWidth, 0.15f},
       {F::CheekFullness, 0.1f}}},
     0.38f, 0.65f, 0.55f, 0.85f, {0.85f, 0.15f, 0, 0, 0, 0}, {0.9f, 0.1f, 0, 0, 0, 0}, {0.9f, 0.1f, 0.0f, 0.0f},
     0.0f, -0.1f, 0.4f, -1.5f, 1.0f, 0.1f, 0.1f},
    {{"pacific_islander", "Pacific Islander", "Oceania", 177.0f, 166.0f},
     {{{F::NoseWidth, 0.5f}, {F::NoseBridge, -0.2f}, {F::NostrilFlare, 0.3f}, {F::UpperLip, 0.4f}, {F::LowerLip, 0.45f},
       {F::JawWidth, 0.4f}, {F::ChinWidth, 0.3f}, {F::Cheekbones, 0.3f}, {F::CheekFullness, 0.3f}, {F::LidFold, 0.1f},
       {F::EyeDepth, -0.1f}, {F::ChinProjection, 0.1f}}},
     0.45f, 0.72f, 0.55f, 0.80f, {0.85f, 0.15f, 0, 0, 0, 0}, {0.75f, 0.25f, 0, 0, 0, 0}, {0.3f, 0.35f, 0.3f, 0.05f},
     0.0f, 0.0f, 0.8f, 0.0f, 0.0f, 0.25f, 0.2f},
    {{"australian_aboriginal", "Aboriginal Australian", "Oceania", 174.0f, 162.0f},
     {{{F::BrowRidge, 0.6f}, {F::EyeDepth, 0.5f}, {F::NoseWidth, 0.7f}, {F::NoseBridge, -0.3f}, {F::NostrilFlare, 0.5f},
       {F::NoseProjection, -0.1f}, {F::UpperLip, 0.4f}, {F::LowerLip, 0.45f}, {F::Forehead, -0.2f},
       {F::ChinProjection, -0.1f}, {F::JawWidth, 0.15f}, {F::MouthWidth, 0.2f}}},
     0.68f, 0.95f, 0.40f, 0.62f, {0.85f, 0.15f, 0, 0, 0, 0}, {0.6f, 0.3f, 0.08f, 0.02f, 0, 0}, {0.15f, 0.4f, 0.4f, 0.05f},
     0.0f, 0.0f, 1.1f, 3.0f, -1.5f, -0.2f, 0.0f},
};
// clang-format on

constexpr auto make_infos() {
    std::array<HeritageInfo, kHeritageCount> a{};
    for (std::size_t i = 0; i < kHeritageCount; ++i) a[i] = kRecipes[i].info;
    return a;
}
constexpr std::array<HeritageInfo, kHeritageCount> kInfos = make_infos();

// The same portable splitmix64 stream the other generators use.
struct Rng {
    std::uint64_t s;
    std::uint64_t next() {
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    float uniform() { return float(double(next() >> 11) * (1.0 / 9007199254740992.0)); }
    float normal() {
        const double u = 1.0 - double(next() >> 11) * (1.0 / 9007199254740992.0);
        const double v = double(next() >> 11) * (1.0 / 9007199254740992.0);
        return float(std::sqrt(-2.0 * std::log(u)) * std::cos(6.283185307179586 * v));
    }
    template <std::size_t N> std::size_t pick(const std::array<float, N>& w) {
        float total = 0;
        for (const float x : w) total += x;
        if (!(total > 0)) return 0;
        float u = uniform() * total;
        for (std::size_t i = 0; i < N; ++i)
            if ((u -= w[i]) < 0) return i;
        return N - 1;
    }
};

float finite_or(float v, float fallback) { return std::isfinite(v) ? v : fallback; }

// Normalised weights; all zero (or invalid) gives all zero.
std::array<float, kHeritageCount> normalised(const HeritageMix& mix) {
    std::array<float, kHeritageCount> w{};
    double total = 0; // in double: weights near FLT_MAX overflowed a float sum and the mix vanished (ADR-1423)
    for (std::size_t i = 0; i < kHeritageCount; ++i) {
        w[i] = std::max(0.0f, finite_or(mix.weight[i], 0.0f));
        total += w[i];
    }
    if (total > 0)
        for (float& x : w) x = static_cast<float>(x / total);
    return w;
}

// The blended recipe of a mix (weights normalised to 1).
struct Blend {
    bool any{false};
    std::array<float, kFaceShapeCount> face{};
    float tone_lo{0}, tone_hi{0}, warmth_lo{0}, warmth_hi{0};
    std::array<float, 6> iris{}, hair{};
    std::array<float, kTextureCount> texture{};
    float freckles{0}, brows{0}, beard{0}, inside_leg{0}, torso{0}, fullness{0}, frame{0};
    float height_male{0}, height_female{0};
};
Blend blend(const HeritageMix& mix) {
    Blend b;
    const auto w = normalised(mix);
    for (std::size_t i = 0; i < kHeritageCount; ++i) {
        const float k = w[i];
        if (k <= 0) continue;
        b.any = true;
        const Recipe& r = kRecipes[i];
        for (const FaceValue& f : r.face) b.face[std::size_t(f.shape)] += k * f.v;
        b.tone_lo += k * r.tone_lo, b.tone_hi += k * r.tone_hi;
        b.warmth_lo += k * r.warmth_lo, b.warmth_hi += k * r.warmth_hi;
        for (std::size_t j = 0; j < 6; ++j) b.iris[j] += k * r.iris[j], b.hair[j] += k * r.hair[j];
        for (std::size_t j = 0; j < kTextureCount; ++j) b.texture[j] += k * r.texture[j];
        b.freckles += k * r.freckles, b.brows += k * r.brows, b.beard += k * r.beard;
        b.inside_leg += k * r.inside_leg, b.torso += k * r.torso, b.fullness += k * r.fullness, b.frame += k * r.frame;
        b.height_male += k * r.info.height_male_cm, b.height_female += k * r.info.height_female_cm;
    }
    return b;
}

float sex_of(const HeritageMix& mix) { return std::clamp(finite_or(mix.sex, 0.0f), -1.0f, 1.0f); }
float strength_of(const HeritageMix& mix) { return std::clamp(finite_or(mix.strength, 1.0f), 0.0f, 1.5f); }
float variation_of(const HeritageMix& mix) { return std::clamp(finite_or(mix.variation, 1.0f), 0.0f, 2.0f); }
// Rounded to 0.01 so .gbody text stays short (it round-trips any float exactly anyway).
float r2(float v) { return std::round(v * 100.0f) / 100.0f; }

constexpr std::uint64_t kDesignSalt = 0x4845524954414745ull; // "HERITAGE"
constexpr std::uint64_t kLookSalt = 0x484552495F4C4F4Bull;

} // namespace

std::span<const HeritageInfo> heritages() noexcept { return kInfos; }

int heritage_index(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kHeritageCount; ++i)
        if (kInfos[i].name == name) return int(i);
    return -1;
}

std::string parse_heritage(std::string_view spec, HeritageMix& mix) {
    HeritageMix out = mix;
    out.weight = {};
    bool any = false;
    while (!spec.empty()) {
        const std::size_t comma = spec.find(',');
        std::string_view item = spec.substr(0, comma);
        spec = comma == std::string_view::npos ? std::string_view{} : spec.substr(comma + 1);
        while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
        while (!item.empty() && item.back() == ' ') item.remove_suffix(1);
        if (item.empty()) continue;
        const std::size_t eq = item.find('=');
        const std::string_view name = item.substr(0, eq);
        const int h = heritage_index(name);
        if (h < 0) return std::format("unknown heritage '{}'", name);
        float v = 1.0f;
        if (eq != std::string_view::npos) {
            const std::string_view num = item.substr(eq + 1);
            double x = 0;
            const auto r = from_chars_double(num.data(), num.data() + num.size(), x);
            v = float(x);
            if (r.ec != std::errc{} || r.ptr != num.data() + num.size() || !std::isfinite(v) || v < 0.0f)
                return std::format("heritage '{}' needs a weight of 0 or more, not '{}'", name, num);
        }
        out.weight[std::size_t(h)] += v;
        any = any || v > 0.0f;
    }
    if (!any) return "no heritage weight above 0";
    mix = out;
    return {};
}

Design heritage_design(const HeritageMix& mix) {
    const float sex = sex_of(mix), strength = strength_of(mix), variation = variation_of(mix);
    // The individual: random()'s identity, proportions, face shapes, brows and asymmetry.
    Design d = random(mix.seed ^ kDesignSalt, variation);
    if (variation <= 0.0f) {
        d.raw.asymmetry = 1.0f;
        d.raw.asymmetry_seed = std::uint32_t((mix.seed ^ kDesignSalt) >> 32) | 1u;
    }
    const Blend b = blend(mix);
    // Heritage face averages on top of the individual's face (realistic controls only: the
    // stylisation shapes stay at 0, as in random()).
    for (std::size_t i = 0; i < kFaceShapeCount; ++i)
        if (b.face[i] != 0.0f) d.raw.face[i] = r2(std::clamp(d.raw.face[i] + strength * b.face[i], -1.0f, 1.0f));
    d.raw.brows.density = std::clamp(d.raw.brows.density + strength * b.brows, 0.2f, 1.6f);
    // Sex characteristics, as the presets set them (average_male / average_female).
    auto& s = d.sliders.value;
    s[std::size_t(Slider::Frame)] = r2(std::clamp(0.6f * sex + strength * b.frame, -1.0f, 1.0f));
    s[std::size_t(Slider::FaceCharacter)] = r2(sex < 0 ? 0.5f * sex : 0.3f * sex);
    s[std::size_t(Slider::Belly)] = r2(sex < 0 ? 0.5f * sex : 0.0f);
    if (b.any) {
        s[std::size_t(Slider::InsideLeg)] = r2(strength * b.inside_leg);
        s[std::size_t(Slider::TorsoLength)] = r2(strength * b.torso);
        s[std::size_t(Slider::Fullness)] = r2(std::clamp(strength * b.fullness, -1.0f, 1.0f));
        // Height: the heritage's mean for this sex with a typical adult spread (about 7 cm for
        // men, 6.5 cm for women), drawn from its own stream so the face above does not shift.
        Rng rng{mix.seed ^ kDesignSalt ^ 0x5A5A5A5A5A5A5A5Aull};
        const float f = 0.5f * (1.0f - sex); // 1 female .. 0 male
        const float mean = f * b.height_female + (1.0f - f) * b.height_male;
        const float sd = f * 6.5f + (1.0f - f) * 7.0f;
        const float z = std::clamp(rng.normal(), -2.2f, 2.2f);
        d.raw.height_cm = std::round((mean + z * sd * std::min(variation, 1.0f)) * 10.0f) / 10.0f;
    }
    return d;
}

Look heritage_look(const HeritageMix& mix, const Look& keep) {
    const float sex = sex_of(mix);
    const float f = 0.5f * (1.0f - sex); // 1 female .. 0 male
    // random_look gives the per-person details (flush, pores, parting, sweep, layers, grey, seeds).
    Look l = random_look(mix.seed ^ kLookSalt, keep);
    const Blend b = blend(mix);
    Rng rng{mix.seed ^ kLookSalt ^ 0x1234567887654321ull};
    SkinLook& k = l.skin;
    k.seed = mix.seed & 0x1FFFFFFFFFFFFFull; // the skin detail seed is the person's (text keeps 53 bits)
    if (b.any) {
        k.tone = std::clamp(b.tone_lo + (b.tone_hi - b.tone_lo) * rng.uniform(), 0.0f, 1.0f);
        k.warmth = std::clamp(b.warmth_lo + (b.warmth_hi - b.warmth_lo) * rng.uniform(), 0.0f, 1.0f);
        k.flush = std::clamp(0.3f + 0.45f * rng.uniform() - 0.15f * k.tone, 0.0f, 1.0f);
        const float light = std::clamp(1.0f - (k.tone - 0.16f) * 2.6f, 0.0f, 1.0f);
        k.freckles = rng.uniform() < std::min(0.9f, 0.35f * b.freckles * std::max(light, 0.2f)) ? r2(0.15f + 0.6f * rng.uniform()) : 0.0f;
        k.iris_color = kIris[rng.pick(b.iris)];
        k.hair_color = kHair[rng.pick(b.hair)];
        for (float& c : k.hair_color) c = std::clamp(c * (0.85f + 0.3f * rng.uniform()), 0.0f, 1.0f);
        k.brows = std::clamp(0.55f + 0.3f * rng.uniform() + 0.3f * b.brows, 0.0f, 1.0f);
    } else {
        (void)rng.uniform();
    }
    // Hair texture, then a style that suits it and the sex (HairStyle order: none, crop, side part,
    // bob, long, buzz, slicked back, curly, afro, wavy, ponytail, pixie).
    const std::array<float, kTextureCount> texture = b.any ? b.texture : std::array<float, kTextureCount>{0.6f, 0.25f, 0.1f, 0.05f};
    const Texture t = Texture(rng.pick(texture));
    using Weights = std::array<float, kHairStyleCount>;
    static constexpr Weights kMale[kTextureCount] = {
        {0, 0.3f, 0.3f, 0, 0.05f, 0.12f, 0.15f, 0, 0, 0, 0, 0.03f},
        {0, 0.25f, 0.25f, 0, 0.05f, 0.1f, 0.1f, 0, 0, 0.25f, 0, 0},
        {0, 0.25f, 0, 0, 0, 0.15f, 0, 0.5f, 0.1f, 0, 0, 0},
        {0, 0.3f, 0, 0, 0, 0.35f, 0, 0.1f, 0.25f, 0, 0, 0},
    };
    static constexpr Weights kFemale[kTextureCount] = {
        {0, 0, 0.1f, 0.25f, 0.35f, 0, 0, 0, 0, 0, 0.2f, 0.1f},
        {0, 0, 0, 0.15f, 0.2f, 0, 0, 0, 0, 0.45f, 0.2f, 0},
        {0, 0, 0, 0.1f, 0, 0, 0, 0.55f, 0.15f, 0, 0.2f, 0},
        {0, 0, 0, 0, 0, 0.1f, 0, 0.25f, 0.45f, 0, 0.2f, 0},
    };
    Weights sw{};
    for (std::size_t i = 0; i < kHairStyleCount; ++i) sw[i] = f * kFemale[t][i] + (1.0f - f) * kMale[t][i];
    l.hair_style = HairStyle(rng.pick(sw));
    // The texture's curl on top of the style's own (curly, afro and wavy already curl).
    static constexpr float kCurl[kTextureCount] = {0.0f, 0.45f, 0.75f, 0.95f};
    static constexpr float kCurlSize[kTextureCount] = {1.0f, 1.4f, 0.8f, 0.4f};
    float base = 0.0f;
    if (l.hair_style == HairStyle::Curly) base = 0.8f;
    if (l.hair_style == HairStyle::Afro) base = 1.0f;
    if (l.hair_style == HairStyle::Wavy) base = 0.6f;
    const float curl = t == Straight ? 0.0f : std::clamp(kCurl[t] + 0.1f * (rng.uniform() - 0.5f), 0.0f, 1.0f);
    l.hair.curl = r2(std::max(0.0f, curl - base));
    l.hair.curl_size = t == Straight ? 1.0f : r2(kCurlSize[t] * (0.85f + 0.3f * rng.uniform()));
    if (t == Coily) l.hair.frizz = r2(std::max(l.hair.frizz, 0.2f + 0.2f * rng.uniform()));
    if (f > 0.5f) l.hair.recession = 0.0f, l.hair.crown = 0.0f; // pattern loss is rare and late in women
    // Facial hair: men only, as often and as dense as the heritage's beard growth.
    l.beard_style = BeardStyle::None;
    l.beard = {};
    k.stubble = 0.0f;
    const float beard = b.any ? b.beard : 1.0f;
    if (sex > 0.2f) {
        if (rng.uniform() < std::min(0.9f, 0.35f * beard)) k.stubble = r2(std::clamp((0.2f + 0.6f * rng.uniform()) * beard, 0.0f, 1.0f));
        if (rng.uniform() < std::min(0.6f, 0.22f * beard)) {
            const std::array<float, kBeardStyleCount - 1> bw{0.15f, 0.15f, 0.1f, 0.3f, 0.22f, 0.08f};
            l.beard_style = BeardStyle(1 + rng.pick(bw));
            l.beard.length = r2(0.75f + 0.5f * rng.uniform());
            l.beard.density = r2(std::clamp((0.8f + 0.4f * rng.uniform()) * std::sqrt(beard), 0.3f, 1.5f));
            l.beard.grey = l.hair.grey > 0 ? r2(std::min(1.0f, l.hair.grey + 0.2f * rng.uniform())) : 0.0f;
        }
    }
    l.flat_color = skin_base_color(k);
    return l;
}

} // namespace gamut::anatomy::mimic
