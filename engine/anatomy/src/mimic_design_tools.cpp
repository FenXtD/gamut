// SPDX-License-Identifier: Apache-2.0
// MIMIC Human (ADR-0794): design tools. Blend, inherit, mirror, exaggerate, partial randomise and
// per-feature distance over Design values, all through one channel list so every value of a
// Design is handled the same way by every tool.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace gamut::anatomy::mimic {

namespace {

constexpr std::string_view kFeatureNames[kFeatureCount] = {
    "body", "head", "nose", "eyes", "mouth", "jaw", "cheeks", "forehead", "ears", "brows", "detail", "stylize", "age",
    "asymmetry", "height",
};

// FaceShape order (ADR-0629 .. ADR-0793, ADR-2666).
constexpr Feature kFaceFeature[kFaceShapeCount] = {
    Feature::Nose,     Feature::Nose,    Feature::Nose,    Feature::Nose,    // width, length, projection, bridge
    Feature::Cheeks,   Feature::Cheeks,                                       // cheekbones, fullness
    Feature::Jaw,      Feature::Jaw,     Feature::Jaw,     Feature::Jaw,     // jaw width, chin projection/height/width
    Feature::Mouth,    Feature::Mouth,   Feature::Mouth,                      // upper, lower lip, mouth width
    Feature::Forehead, Feature::Forehead,                                     // brow ridge, forehead
    Feature::Eyes,     Feature::Eyes,    Feature::Eyes,    Feature::Eyes,    Feature::Eyes, Feature::Eyes, // spacing .. open
    Feature::Stylize,  Feature::Stylize, Feature::Stylize, Feature::Stylize, // nose size, lower face, V jaw, eye scale
    Feature::Ears,     Feature::Ears,                                         // ear size, protrusion
    Feature::Eyes,                                                            // lid fold
    Feature::Nose,     Feature::Nose,    Feature::Nose,                       // nostril flare, tip, hump
    Feature::Mouth,    Feature::Mouth,   Feature::Mouth,                      // corners, height, philtrum
    Feature::Cheeks,   Feature::Jaw,     Feature::Forehead, Feature::Jaw,    // cheek hollow, chin cleft, temples, double chin
    Feature::Age,                                                             // face age
    Feature::Eyes,                                                            // lid crease (ADR-2666)
};
static_assert(std::size(kFaceFeature) == kFaceShapeCount);

constexpr FeatureMask kFaceMask = feature_bit(Feature::Head) | feature_bit(Feature::Nose) | feature_bit(Feature::Eyes) |
                                  feature_bit(Feature::Mouth) | feature_bit(Feature::Jaw) | feature_bit(Feature::Cheeks) |
                                  feature_bit(Feature::Forehead) | feature_bit(Feature::Ears) | feature_bit(Feature::Brows) |
                                  feature_bit(Feature::Stylize) | feature_bit(Feature::Age);

// One float of a Design: where it lives, which feature owns it, its range, neutral value and
// population spread. `spread` is random()'s standard deviation (0 for art controls random() leaves
// alone); `scale` normalises distances (spread, or a nominal spread for the art controls).
struct Channel {
    float* value{nullptr};
    Feature feature{Feature::Body};
    float lo{-1}, hi{1}, neutral{0};
    float spread{0}, scale{1};
};

// Every float channel of `d` in a fixed order. Pointers stay valid while `d` lives.
std::vector<Channel> channels(Design& d) {
    std::vector<Channel> out;
    out.reserve(400);
    Params& p = d.raw;
    const auto add = [&](float& v, Feature f, float lo, float hi, float neutral, float spread, float scale) {
        out.push_back({&v, f, lo, hi, neutral, spread, scale > 0 ? scale : 1.0f});
    };
    for (std::size_t i = 0; i < kIdentityCount; ++i) {
        const Feature f = (i >= 20 && i < 40) ? Feature::Head : Feature::Body;
        add(p.identity[i], f, -5.0f, 5.0f, 0.0f, 0.8f, 0.8f);
    }
    // random() varies the long-bone and hand proportions by an eighth of their half range.
    static constexpr std::string_view kVaried[] = {"spine_length", "neck_length", "shoulder_width", "uparms", "lowarms",
                                                   "l_hands",      "r_hands",     "hip_width",      "uplegs", "lowlegs"};
    const auto props = proportions();
    for (std::size_t i = 0; i < kProportionCount; ++i) {
        const ProportionInfo& pi = props[i];
        const float sd = 0.125f * (pi.max - pi.min) * 0.5f;
        const bool varied = std::find(std::begin(kVaried), std::end(kVaried), pi.name) != std::end(kVaried);
        add(p.proportions[i], Feature::Body, pi.min, pi.max, 0.0f, varied ? sd : 0.0f, sd > 0 ? sd : 1.0f);
    }
    for (std::size_t i = 0; i < kGirthCount; ++i) add(p.girth[i], Feature::Body, -0.3f, 0.5f, 0.0f, 0.0f, 0.1f);
    for (std::size_t i = 0; i < kGirthCount; ++i) add(p.girth_side[i], Feature::Asymmetry, -0.2f, 0.2f, 0.0f, 0.0f, 0.05f);
    for (std::size_t i = 0; i < kFaceShapeCount; ++i) {
        const Feature f = kFaceFeature[i];
        // random() draws the realistic shapes (before NoseSize) at 0.3; the rest are art controls.
        const float sd = i < std::size_t(FaceShape::NoseSize) ? 0.3f : 0.0f;
        add(p.face[i], f, -1.0f, 1.0f, 0.0f, sd, 0.3f);
    }
    for (std::size_t i = 0; i < kFaceShapeCount; ++i) add(p.face_side[i], Feature::Asymmetry, -0.5f, 0.5f, 0.0f, 0.0f, 0.1f);
    // Head Sculpt handles (ADR-1641): art controls in mm; random() leaves them at 0.
    for (std::size_t i = 0; i < kSculptHandleCount; ++i) {
        const std::string_view g = sculpt_handles()[i].group;
        const Feature f = g == "Nose" ? Feature::Nose : g == "Eyes" ? Feature::Eyes : g == "Mouth" ? Feature::Mouth
                        : g == "Jaw" ? Feature::Jaw : g == "Cheeks" ? Feature::Cheeks : Feature::Forehead;
        for (float& c : p.sculpt[i]) add(c, f, -kSculptLimitMm, kSculptLimitMm, 0.0f, 0.0f, 2.0f);
        for (float& c : p.sculpt_side[i]) add(c, Feature::Asymmetry, -kSculptLimitMm, kSculptLimitMm, 0.0f, 0.0f, 1.0f);
    }
    // GNM head identity (ADR-1361): head shape; random() leaves it at 0, so older seeds are unchanged.
    for (std::size_t i = 0; i < kGnmIdentityCount; ++i) add(p.gnm[i], Feature::Head, -kGnmLimit, kGnmLimit, 0.0f, 0.0f, 0.8f);
    static constexpr float kBrowSpread[] = {0.2f, 0.12f, 0.35f, 0.1f, 0.0f, 0.0f};
    std::size_t bi = 0;
    for (const BrowControlInfo& bc : brow_controls()) {
        const float sd = bi < std::size(kBrowSpread) ? kBrowSpread[bi] : 0.0f;
        add(p.brows.*(bc.field), Feature::Brows, bc.min, bc.max, bc.neutral, sd, sd > 0 ? sd : 0.3f);
        ++bi;
    }
    // ADR-1365: left-right brow differences are asymmetry channels random() leaves at 0.
    for (const BrowSideControlInfo& bc : brow_side_controls())
        add(p.brow_side.*(bc.field), Feature::Asymmetry, -bc.limit, bc.limit, 0.0f, 0.0f, 0.1f);
    for (float* v : {&p.detail.form, &p.detail.areola, &p.detail.nipple, &p.detail.navel, &p.detail.landmarks,
                     &p.detail.ptosis, &p.detail.cleavage, &p.detail.bust_height, &p.detail.muscle, &p.detail.glutes})
        add(*v, Feature::Detail, -1.0f, v == &p.detail.landmarks ? 2.0f : 1.0f, 0.0f, 0.0f, 0.3f);
    add(p.belly, Feature::Body, -1.0f, 1.0f, 0.0f, 0.0f, 0.3f);
    add(p.head_size, Feature::Head, -1.0f, 1.0f, 0.0f, 0.0f, 0.3f);
    add(p.asymmetry, Feature::Asymmetry, 0.0f, 2.0f, 0.0f, 0.0f, 0.5f);
    const auto list = sliders();
    for (std::size_t i = 0; i < kSliderCount; ++i) {
        const SliderInfo& si = list[i];
        Feature f = Feature::Body;
        if (si.group == "Asymmetry") f = Feature::Asymmetry;
        else if (si.group == "Detail") f = Feature::Detail;
        else if (i == std::size_t(Slider::FaceCharacter)) f = Feature::Head;
        add(d.sliders.value[i], f, si.min, si.max, 0.0f, 0.0f, (si.max - si.min) / 6.0f);
    }
    return out;
}

bool has(FeatureMask m, Feature f) noexcept { return (m & feature_bit(f)) != 0; }

float clamp_to(const Channel& c, float v) noexcept {
    if (!std::isfinite(v)) return c.neutral;
    return std::clamp(v, c.lo, c.hi);
}

// Round-trips through .gbody exactly and keeps clamps of the nested structs.
void finish(Design& d) {
    d.raw.detail = d.raw.detail.clamped();
    d.raw.brows = d.raw.brows.clamped();
    d.raw.brow_side = d.raw.brow_side.clamped();
}

struct Rng {
    std::uint64_t s;
    std::uint64_t next() {
        std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    double uniform() { return double(next() >> 11) * (1.0 / 9007199254740992.0); }
    double normal() {
        const double u = 1.0 - uniform(), v = uniform();
        return std::sqrt(-2.0 * std::log(u)) * std::cos(6.283185307179586 * v);
    }
};

// Sex characteristics a design shows (-1 .. 1), from the sliders heritage_design() and the
// presets set (Frame = 0.6 x sex).
float sex_of(const Design& d) noexcept {
    return std::clamp(d.sliders.value[std::size_t(Slider::Frame)] / 0.6f, -1.0f, 1.0f);
}
// The sex sliders a design of sex `s` carries (heritage_design()'s convention).
void sex_sliders(float s, float& frame, float& face, float& belly) noexcept {
    frame = 0.6f * s;
    face = s < 0 ? 0.5f * s : 0.3f * s;
    belly = s < 0 ? 0.5f * s : 0.0f;
}

float standing_height(const Design& d) {
    if (d.raw.height_cm > 0.0f) return d.raw.height_cm;
    const Body body = generate(d.resolve());
    return measure(body).height_cm;
}

// "l_..." <-> "r_..." proportion pairs.
std::vector<std::pair<std::size_t, std::size_t>> side_pairs() {
    std::vector<std::pair<std::size_t, std::size_t>> out;
    const auto props = proportions();
    for (std::size_t i = 0; i < props.size(); ++i) {
        const std::string_view n = props[i].name;
        if (!n.starts_with("l_")) continue;
        const std::string other = "r_" + std::string(n.substr(2));
        const int j = proportion_index(other);
        if (j >= 0) out.emplace_back(i, std::size_t(j));
    }
    return out;
}

} // namespace

std::span<const std::string_view> feature_names() noexcept { return kFeatureNames; }

Feature face_shape_feature(std::size_t face_shape) noexcept {
    return face_shape < kFaceShapeCount ? kFaceFeature[face_shape] : Feature::Head;
}

std::string parse_features(std::string_view spec, FeatureMask& out) {
    FeatureMask m = 0;
    while (!spec.empty()) {
        const std::size_t comma = spec.find(',');
        std::string_view name = spec.substr(0, comma);
        spec = comma == std::string_view::npos ? std::string_view{} : spec.substr(comma + 1);
        while (!name.empty() && name.front() == ' ') name.remove_prefix(1);
        while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
        if (name.empty() || name == "none") continue;
        if (name == "all") {
            m |= kAllFeatures;
            continue;
        }
        if (name == "face") {
            m |= kFaceMask;
            continue;
        }
        bool found = false;
        for (std::size_t i = 0; i < kFeatureCount; ++i)
            if (kFeatureNames[i] == name) m |= 1u << i, found = true;
        if (!found) return "unknown feature '" + std::string(name) + "'";
    }
    out = m;
    return {};
}

Design blend(std::span<const Design> designs, std::span<const float> weights, FeatureMask features) {
    if (designs.empty()) return {};
    Design out = designs[0];
    if (weights.size() != designs.size()) return out;
    double total = 0;
    std::size_t heaviest = 0;
    for (std::size_t i = 0; i < weights.size(); ++i) {
        const float w = std::isfinite(weights[i]) ? weights[i] : 0.0f;
        total += w;
        if (w > (std::isfinite(weights[heaviest]) ? weights[heaviest] : 0.0f)) heaviest = i;
    }
    // Weights may be negative for extrapolation (mix with t outside 0 .. 1), but must not cancel.
    if (!(std::abs(total) > 1e-9)) return out;
    std::vector<Design> copies(designs.begin(), designs.end());
    std::vector<std::vector<Channel>> ch;
    ch.reserve(copies.size());
    for (Design& c : copies) ch.push_back(channels(c));
    std::vector<Channel> dst = channels(out);
    for (std::size_t k = 0; k < dst.size(); ++k) {
        if (!has(features, dst[k].feature)) continue;
        double v = 0;
        for (std::size_t i = 0; i < copies.size(); ++i) {
            const float w = std::isfinite(weights[i]) ? weights[i] : 0.0f;
            v += double(w) * double(*ch[i][k].value);
        }
        *dst[k].value = clamp_to(dst[k], float(v / total));
    }
    if (has(features, Feature::Asymmetry)) out.raw.asymmetry_seed = designs[heaviest].raw.asymmetry_seed;
    if (has(features, Feature::Height)) {
        double h = 0, hw = 0;
        for (std::size_t i = 0; i < designs.size(); ++i)
            if (designs[i].raw.height_cm > 0.0f && std::isfinite(weights[i])) h += weights[i] * designs[i].raw.height_cm, hw += weights[i];
        out.raw.height_cm = std::abs(hw) > 1e-9 ? std::clamp(float(h / hw), 50.0f, 250.0f) : 0.0f;
    }
    finish(out);
    return out;
}

Design mix(const Design& a, const Design& b, float t, FeatureMask features) {
    if (!std::isfinite(t)) return a;
    t = std::clamp(t, -1.0f, 2.0f);
    const std::array<Design, 2> d{a, b};
    const std::array<float, 2> w{1.0f - t, t};
    // Extrapolated mixes keep a's explicit height rather than divide by a near-zero weight sum.
    if (t <= 0.0f || t >= 1.0f) {
        Design out = blend(d, w, features & ~feature_bit(Feature::Height));
        if (has(features, Feature::Height)) out.raw.height_cm = (t >= 1.0f ? b : a).raw.height_cm;
        return out;
    }
    return blend(d, w, features);
}

Design inherit(const Design& a, const Design& b, std::uint64_t seed, const InheritOptions& o) {
    const float sex = std::isfinite(o.sex) ? std::clamp(o.sex, -1.0f, 1.0f) : 0.0f;
    const float like = std::isfinite(o.likeness) ? std::clamp(o.likeness, -1.0f, 1.0f) : 0.0f;
    const float var = std::isfinite(o.variation) ? std::clamp(o.variation, 0.0f, 2.0f) : 1.0f;
    Rng rng{seed ^ 0xC3A5C85C97CB3127ull};
    // Each feature takes its own share of parent b, around 0.5 + likeness / 2.
    std::array<float, kFeatureCount> share{};
    for (float& s : share) s = std::clamp(0.5f + 0.4f * like + float(rng.normal()) * 0.2f, 0.0f, 1.0f);

    // Parents with their own sex characteristics removed, so a daughter of a man and a woman does
    // not inherit an androgynous frame.
    Design pa = a, pb = b;
    for (Design* p : {&pa, &pb}) {
        float fr = 0, fc = 0, be = 0;
        sex_sliders(sex_of(*p), fr, fc, be);
        p->sliders.value[std::size_t(Slider::Frame)] -= fr;
        p->sliders.value[std::size_t(Slider::FaceCharacter)] -= fc;
        p->sliders.value[std::size_t(Slider::Belly)] -= be;
    }

    Design child = pa;
    std::vector<Channel> ca = channels(pa), cb = channels(pb), cc = channels(child);
    // Within-family variation: half the population spread (segregation variance is about half the
    // population variance for additive traits; sqrt(1/2) ~ 0.7, of which the per-feature shares
    // above already supply part).
    for (std::size_t k = 0; k < cc.size(); ++k) {
        const float s = share[std::size_t(cc[k].feature)];
        float v = *ca[k].value + (*cb[k].value - *ca[k].value) * s;
        if (cc[k].spread > 0.0f && var > 0.0f) v += float(rng.normal()) * 0.5f * var * cc[k].spread;
        *cc[k].value = clamp_to(cc[k], v);
    }
    // Left and right bones the parents share stay symmetric in the child.
    for (const auto& [l, r] : side_pairs())
        if (a.raw.proportions[l] == a.raw.proportions[r] && b.raw.proportions[l] == b.raw.proportions[r])
            child.raw.proportions[r] = child.raw.proportions[l];
    float fr = 0, fc = 0, be = 0;
    sex_sliders(sex, fr, fc, be);
    auto& sv = child.sliders.value;
    sv[std::size_t(Slider::Frame)] = std::clamp(sv[std::size_t(Slider::Frame)] + fr, -1.0f, 1.0f);
    sv[std::size_t(Slider::FaceCharacter)] = std::clamp(sv[std::size_t(Slider::FaceCharacter)] + fc, -1.0f, 1.0f);
    sv[std::size_t(Slider::Belly)] = std::clamp(sv[std::size_t(Slider::Belly)] + be, -1.0f, 1.0f);
    // A new person has a new asymmetry pattern of a typical size.
    child.raw.asymmetry = std::clamp(0.5f * (a.raw.asymmetry + b.raw.asymmetry), 0.0f, 2.0f);
    if (child.raw.asymmetry == 0.0f && var > 0.0f) child.raw.asymmetry = 1.0f;
    child.raw.asymmetry_seed = std::uint32_t(rng.next() >> 32) | 1u;
    // Opt-in detail is not inherited.
    child.raw.genitals = Genitals{};
    // Height: each parent's height moved to the child's sex (6.5 cm per unit of sex), averaged with
    // the likeness weighting, plus within-family spread.
    const float ha = standing_height(a) + 6.5f * (sex - sex_of(a));
    const float hb = standing_height(b) + 6.5f * (sex - sex_of(b));
    const float wb = std::clamp(0.5f + 0.4f * like, 0.0f, 1.0f);
    const float z = std::clamp(float(rng.normal()), -2.5f, 2.5f);
    const float h = ha + (hb - ha) * wb + z * 5.0f * std::min(var, 1.5f);
    child.raw.height_cm = std::round(std::clamp(h, 120.0f, 230.0f) * 10.0f) / 10.0f;
    finish(child);
    return child;
}

Design mirror(const Design& d, MirrorMode mode) {
    Design out = d;
    Params& p = out.raw;
    const auto pairs = side_pairs();
    const auto list = sliders();
    if (mode == MirrorMode::Symmetric) {
        p.girth_side.fill(0.0f);
        p.face_side.fill(0.0f);
        for (auto& a : p.sculpt_side) a = {};
        for (std::size_t i = 0; i < kSculptHandleCount; ++i) // midline handles move straight forward/up
            if (!sculpt_handles()[i].paired) p.sculpt[i][0] = 0.0f;
        p.brow_side = {};
        p.asymmetry = 0.0f;
        for (const auto& [l, r] : pairs) {
            const float m = 0.5f * (p.proportions[l] + p.proportions[r]);
            p.proportions[l] = p.proportions[r] = m;
        }
        for (std::size_t i = 0; i < kSliderCount; ++i)
            if (list[i].group == "Asymmetry") out.sliders.value[i] = 0.0f;
    } else {
        for (float& v : p.girth_side) v = -v;
        for (float& v : p.face_side) v = -v;
        // ADR-1641: left = a + s, right = mirror_x(a - s), so a flip negates s (and x on the midline).
        for (auto& a : p.sculpt_side) for (float& v : a) v = -v;
        for (std::size_t i = 0; i < kSculptHandleCount; ++i)
            if (!sculpt_handles()[i].paired) p.sculpt[i][0] = -p.sculpt[i][0];
        for (const BrowSideControlInfo& bc : brow_side_controls()) p.brow_side.*bc.field = -(p.brow_side.*bc.field);
        for (const auto& [l, r] : pairs) std::swap(p.proportions[l], p.proportions[r]);
        for (std::size_t i = 0; i < kSliderCount; ++i)
            if (list[i].group == "Asymmetry") out.sliders.value[i] = -out.sliders.value[i];
    }
    // -0.0 would write as "-0" in .gbody; keep zeros positive.
    for (float& v : p.girth_side) v += 0.0f;
    for (float& v : p.face_side) v += 0.0f;
    for (auto& a : p.sculpt) for (float& v : a) v += 0.0f;
    for (auto& a : p.sculpt_side) for (float& v : a) v += 0.0f;
    for (const BrowSideControlInfo& bc : brow_side_controls()) p.brow_side.*bc.field += 0.0f;
    for (float& v : out.sliders.value) v += 0.0f;
    return out;
}

Design exaggerate(const Design& d, float factor, FeatureMask features) {
    Design out = d;
    if (!std::isfinite(factor)) return out;
    factor = std::clamp(factor, 0.0f, 3.0f);
    for (const Channel& c : channels(out)) {
        if (!has(features, c.feature)) continue;
        *c.value = clamp_to(c, c.neutral + (*c.value - c.neutral) * factor);
    }
    finish(out);
    return out;
}

Design randomize(const Design& d, std::uint64_t seed, FeatureMask features, float amount) {
    Design out = d;
    if (!std::isfinite(amount)) return out;
    amount = std::clamp(amount, 0.0f, 1.0f);
    Design r = random(seed);
    const std::vector<Channel> co = channels(out), cr = channels(r);
    for (std::size_t k = 0; k < co.size(); ++k) {
        if (!has(features, co[k].feature)) continue;
        *co[k].value = clamp_to(co[k], *co[k].value + (*cr[k].value - *co[k].value) * amount);
    }
    if (has(features, Feature::Asymmetry) && amount >= 0.5f) out.raw.asymmetry_seed = r.raw.asymmetry_seed;
    finish(out);
    return out;
}

std::array<float, kFeatureCount> feature_distance(const Design& a, const Design& b) {
    Design ca = a, cb = b;
    const std::vector<Channel> xa = channels(ca), xb = channels(cb);
    std::array<double, kFeatureCount> sum{};
    std::array<std::uint32_t, kFeatureCount> n{};
    for (std::size_t k = 0; k < xa.size(); ++k) {
        // Values that vary between people, and art controls either design has moved (at their
        // nominal scale); untouched art controls would only dilute the distance.
        if (!(xa[k].spread > 0.0f) && *xa[k].value == xa[k].neutral && *xb[k].value == xb[k].neutral) continue;
        const double e = double(*xa[k].value - *xb[k].value) / xa[k].scale;
        sum[std::size_t(xa[k].feature)] += e * e;
        ++n[std::size_t(xa[k].feature)];
    }
    std::array<float, kFeatureCount> out{};
    for (std::size_t f = 0; f < kFeatureCount; ++f) out[f] = n[f] ? float(std::sqrt(sum[f] / n[f])) : 0.0f;
    // Height: centimetres over a 7 cm population spread (explicit heights only).
    out[std::size_t(Feature::Height)] = std::abs(a.raw.height_cm - b.raw.height_cm) / 7.0f;
    return out;
}

Look inherit_look(const Look& a, const Look& b, std::uint64_t seed, const InheritOptions& o, const Look& keep) {
    const float sex = std::isfinite(o.sex) ? std::clamp(o.sex, -1.0f, 1.0f) : 0.0f;
    const float like = std::isfinite(o.likeness) ? std::clamp(o.likeness, -1.0f, 1.0f) : 0.0f;
    const float var = std::isfinite(o.variation) ? std::clamp(o.variation, 0.0f, 2.0f) : 1.0f;
    Rng rng{seed ^ 0x9AE16A3B2F90404Full};
    const auto share = [&] { return std::clamp(0.5f + 0.4f * like + float(rng.normal()) * 0.2f, 0.0f, 1.0f); };
    const auto lerp = [](float x, float y, float t) { return x + (y - x) * t; };
    const auto noise = [&](float sd) { return float(rng.normal()) * sd * var; };
    Look l = keep;
    SkinLook& k = l.skin;
    const SkinLook &ka = a.skin, &kb = b.skin;
    float w = share();
    k.tone = std::clamp(lerp(ka.tone, kb.tone, w) + noise(0.03f), 0.0f, 1.0f);
    k.warmth = std::clamp(lerp(ka.warmth, kb.warmth, w) + noise(0.04f), 0.0f, 1.0f);
    k.flush = std::clamp(lerp(ka.flush, kb.flush, share()) + noise(0.05f), 0.0f, 1.0f);
    k.freckles = std::clamp(lerp(ka.freckles, kb.freckles, share()) + noise(0.05f), 0.0f, 1.0f);
    k.pores = std::clamp(lerp(ka.pores, kb.pores, 0.5f), 0.0f, 2.0f);
    k.creases = std::clamp(lerp(ka.creases, kb.creases, 0.5f), 0.0f, 2.0f);
    k.moles = std::clamp(lerp(ka.moles, kb.moles, share()), 0.0f, 3.0f);
    k.brows = std::clamp(lerp(ka.brows, kb.brows, share()), 0.0f, 1.0f);
    k.iris_size = lerp(ka.iris_size, kb.iris_size, 0.5f);
    // Eye colour: the darker iris more often, lightly mixed with the other.
    const auto lum = [](const std::array<float, 3>& c) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; };
    const bool a_darker = lum(ka.iris_color) <= lum(kb.iris_color);
    const bool take_a = rng.uniform() < (a_darker ? 0.75 : 0.25) - 0.2 * like;
    const auto& iris = take_a ? ka.iris_color : kb.iris_color;
    const auto& other = take_a ? kb.iris_color : ka.iris_color;
    for (std::size_t c = 0; c < 3; ++c) k.iris_color[c] = std::clamp(lerp(iris[c], other[c], 0.15f), 0.0f, 1.0f);
    // Hair colour in log space (pigment concentrations blend, not reflectances).
    w = share();
    for (std::size_t c = 0; c < 3; ++c) {
        const float x = std::max(ka.hair_color[c], 1e-4f), y = std::max(kb.hair_color[c], 1e-4f);
        k.hair_color[c] = std::clamp(std::exp(lerp(std::log(x), std::log(y), w)), 0.0f, 1.0f);
    }
    k.seed = (seed ^ 0x2545F4914F6CDD1Dull) & 0x1FFFFFFFFFFFFFull;
    k.stubble = sex > 0.3f ? std::clamp(std::max(ka.stubble, kb.stubble), 0.0f, 1.0f) : 0.0f;
    // The untextured preview colour follows the tone: the same share of the way between the parents'.
    const float tone_t = std::abs(kb.tone - ka.tone) > 1e-4f ? std::clamp((k.tone - ka.tone) / (kb.tone - ka.tone), 0.0f, 1.0f) : 0.5f;
    for (std::size_t c = 0; c < 3; ++c) l.flat_color[c] = lerp(a.flat_color[c], b.flat_color[c], tone_t);
    // Hair: one parent's cut, both parents' texture.
    const bool cut_b = rng.uniform() < 0.5 + 0.4 * like;
    const Look& cut = cut_b ? b : a;
    l.hair_style = cut.hair_style;
    l.hair_length = cut.hair_length;
    l.hair_density = std::clamp(lerp(a.hair_density, b.hair_density, 0.5f), 0.25f, 2.0f);
    l.hair = cut.hair;
    w = share();
    l.hair.curl = std::clamp(lerp(a.hair.curl, b.hair.curl, w) + noise(0.05f), 0.0f, 1.0f);
    l.hair.curl_size = std::clamp(lerp(a.hair.curl_size, b.hair.curl_size, w), 0.3f, 3.0f);
    l.hair.grey = 0.0f;
    l.hair = l.hair.clamped();
    l.hair_seed = std::uint32_t(rng.next() >> 40) | 1u;
    if (l.hair_style == HairStyle::None && (a.hair_style != HairStyle::None || b.hair_style != HairStyle::None))
        l.hair_style = a.hair_style != HairStyle::None ? a.hair_style : b.hair_style;
    if (sex > 0.3f) {
        const Look& bearded = cut.beard_style != BeardStyle::None ? cut : (cut_b ? a : b);
        l.beard_style = bearded.beard_style;
        l.beard = bearded.beard;
        l.beard.grey = 0.0f;
    } else {
        l.beard_style = BeardStyle::None;
        l.beard = BeardShape{};
    }
    return l;
}

// ADR-1568: the blend wheel.
namespace {
std::array<float, 3> wheel_barycentric(float x, float y) noexcept {
    const auto& c = kBlendCorners;
    const float x0 = c[0][0], y0 = c[0][1], x1 = c[1][0], y1 = c[1][1], x2 = c[2][0], y2 = c[2][1];
    const float det = (y1 - y2) * (x0 - x2) + (x2 - x1) * (y0 - y2);
    const float b0 = ((y1 - y2) * (x - x2) + (x2 - x1) * (y - y2)) / det;
    const float b1 = ((y2 - y0) * (x - x2) + (x0 - x2) * (y - y2)) / det;
    return {b0, b1, 1.0f - b0 - b1};
}
} // namespace

std::array<float, 2> clamp_to_blend_wheel(float x, float y) noexcept {
    if (!std::isfinite(x) || !std::isfinite(y)) return {0.0f, 0.0f};
    const std::array<float, 3> b = wheel_barycentric(x, y);
    if (b[0] >= 0 && b[1] >= 0 && b[2] >= 0) return {x, y};
    // The nearest point on the triangle's three edges.
    float best = 1e30f;
    std::array<float, 2> out{0, 0};
    for (int e = 0; e < 3; ++e) {
        const auto& p = kBlendCorners[std::size_t(e)];
        const auto& q = kBlendCorners[std::size_t((e + 1) % 3)];
        const float dx = q[0] - p[0], dy = q[1] - p[1];
        const float t = std::clamp(((x - p[0]) * dx + (y - p[1]) * dy) / (dx * dx + dy * dy), 0.0f, 1.0f);
        const float cx = p[0] + dx * t, cy = p[1] + dy * t;
        const float dd = (x - cx) * (x - cx) + (y - cy) * (y - cy);
        if (dd < best) best = dd, out = {cx, cy};
    }
    return out;
}

std::array<float, 4> blend_wheel_weights(float x, float y) noexcept {
    const std::array<float, 2> p = clamp_to_blend_wheel(x, y);
    std::array<float, 3> b = wheel_barycentric(p[0], p[1]);
    for (float& v : b) v = std::max(v, 0.0f);
    const float sum = b[0] + b[1] + b[2];
    for (float& v : b) v /= sum;
    const float m = std::min({b[0], b[1], b[2]});
    return {3.0f * m, b[0] - m, b[1] - m, b[2] - m};
}

Design blend_wheel(const Design& base, std::span<const Design> corners, const BlendWheel& wheel) {
    if (corners.empty()) return base;
    std::array<Design, 4> src{base, base, base, base};
    for (std::size_t i = 0; i < 3 && i < corners.size(); ++i) src[i + 1] = corners[i];
    Design out = base;
    for (std::size_t f = 0; f < kFeatureCount; ++f) {
        const auto& h = wheel.handle[f == std::size_t(Feature::Height) ? std::size_t(Feature::Body) : f];
        const std::array<float, 4> w = blend_wheel_weights(h[0], h[1]);
        if (w[0] >= 1.0f - 1e-6f) continue; // at the centre: the base, untouched
        // Each pass blends only feature f; every other feature comes from `out`, the first design.
        std::array<Design, 4> d{out, src[1], src[2], src[3]};
        out = blend(d, w, feature_bit(Feature(f)));
    }
    return out;
}

} // namespace gamut::anatomy::mimic
