// SPDX-License-Identifier: Apache-2.0
// Reference hair fibre scattering (ADR-1040): the near-field fibre model of Chiang, Bitterli,
// Tappan and Burley 2016 ("A Practical and Controllable Hair and Fur Model for Production Path
// Tracing"), with d'Eon et al. 2011's longitudinal lobe and absorption from melanin (d'Eon 2011,
// Chiang 2016 eq. 8-10). Header-only and dependency-free beyond core math so offline tools
// (the MIMIC review renderer), bakes and tests can evaluate the same function the real-time fit
// (pbr.frag hair_bsdf, ADR-0984) approximates.
//
// Frame: the fibre tangent T (root to tip). A direction w has longitudinal angle theta (sin theta
// = dot(w, T)) and azimuth phi around T. `h` is where the ray meets the fibre across its width
// (-1..1; 0 is the centre), which a strand rasteriser knows per fragment.
//
// Lobes p = 0 (R, cuticle reflection), 1 (TT, through the fibre), 2 (TRT, internal reflection)
// and a residual p >= 3 lobe that sums the rest in closed form. Scales tilt the cuticle by
// `alpha`, which shifts R toward the root and TT / TRT toward the tip (the two visible
// highlights of real hair).
#pragma once
#include "gamut/core/math.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace gamut::groom::fibre {

inline constexpr float kPi = 3.14159265358979f;
inline constexpr int kLobes = 4; // R, TT, TRT, residual

// Linear RGB triple; kept separate from math::Vec3 so spectral code reads plainly.
struct Rgb {
    float r{0}, g{0}, b{0};
    friend Rgb operator+(Rgb a, Rgb c) { return {a.r + c.r, a.g + c.g, a.b + c.b}; }
    friend Rgb operator*(Rgb a, Rgb c) { return {a.r * c.r, a.g * c.g, a.b * c.b}; }
    friend Rgb operator*(Rgb a, float s) { return {a.r * s, a.g * s, a.b * s}; }
    friend Rgb operator/(Rgb a, Rgb c) { return {a.r / c.r, a.g / c.g, a.b / c.b}; }
    [[nodiscard]] float avg() const { return (r + g + b) / 3.0f; }
};
inline Rgb exp(Rgb a) { return {std::exp(a.r), std::exp(a.g), std::exp(a.b)}; }

// Absorption per unit fibre radius from eumelanin and pheomelanin concentrations (d'Eon 2011,
// as reparametrised by Chiang 2016 eq. 9). Black hair is about 8 eumelanin, brown 1.3, blond 0.3;
// red hair adds pheomelanin.
[[nodiscard]] inline Rgb absorption_from_melanin(float eumelanin, float pheomelanin) {
    return Rgb{0.419f, 0.697f, 1.37f} * eumelanin + Rgb{0.187f, 0.4f, 1.05f} * pheomelanin;
}

// Absorption that gives the fibre this multiple-scattered colour at azimuthal roughness beta_n
// (Chiang 2016 eq. 10, fitted to path-traced hair volumes).
[[nodiscard]] inline Rgb absorption_from_color(Rgb c, float beta_n) {
    const float b = beta_n;
    const float d = 5.969f - 0.215f * b + 2.532f * b * b - 10.73f * b * b * b + 5.574f * b * b * b * b + 0.245f * b * b * b * b * b;
    const auto one = [&](float x) {
        const float l = std::log(std::clamp(x, 1e-4f, 0.9999f)) / d;
        return l * l;
    };
    return {one(c.r), one(c.g), one(c.b)};
}

// The inverse of absorption_from_color: the multiple-scattered colour of a fibre with this
// absorption at azimuthal roughness beta_n. With absorption_from_melanin it turns pigment into the
// colour a groom is specified in, keeping the saturation melanin gives (ADR-2665).
[[nodiscard]] inline Rgb color_from_absorption(Rgb sigma_a, float beta_n) {
    const float b = beta_n;
    const float d = 5.969f - 0.215f * b + 2.532f * b * b - 10.73f * b * b * b + 5.574f * b * b * b * b + 0.245f * b * b * b * b * b;
    const auto one = [&](float s) { return std::exp(-d * std::sqrt(std::max(s, 0.0f))); };
    return {one(sigma_a.r), one(sigma_a.g), one(sigma_a.b)};
}

struct Params {
    Rgb sigma_a{0.84f, 1.39f, 2.74f}; // absorption per unit radius (brown: eumelanin 2)
    float beta_m{0.3f};               // longitudinal roughness (0..1)
    float beta_n{0.3f};               // azimuthal roughness (0..1)
    float alpha{0.035f};              // cuticle scale tilt (radians, about 2 degrees)
    float eta{1.55f};                 // keratin index of refraction
    // Elliptical cross-section (ADR-1136): major / minor axis ratio (1 round; straight East Asian
    // hair about 1.1-1.3, European 1.3-1.5, tightly curled hair more) and the major axis' azimuth
    // about the tangent from the fibre's reference normal (radians; strands twist, so vary it per
    // strand). Following Marschner et al. 2003 (sec. 4.3) the TRT lobe sees an azimuth-dependent
    // index; the approximation holds for mild ellipticity, so the ratio is clamped to 0.67 .. 1.5.
    float ellipse{1.0f};
    float ellipse_angle{0.0f};
};

// Per-fibre constants derived from Params once (variances, logistic scale, tilt terms).
struct Lobes {
    Params p;
    std::array<float, kLobes> v{};      // longitudinal variance per lobe
    float s{0};                         // azimuthal logistic scale
    std::array<float, 3> sin2k{}, cos2k{}; // sin / cos of 2^k alpha
    float eta1{1.55f}, eta2{1.55f};        // Marschner 2003 indices along and across the major axis
};

[[nodiscard]] inline Lobes prepare(const Params& p) {
    Lobes L;
    L.p = p;
    const float bm = std::clamp(p.beta_m, 0.02f, 1.0f), bn = std::clamp(p.beta_n, 0.02f, 1.0f);
    const float t = 0.726f * bm + 0.812f * bm * bm + 3.7f * std::pow(bm, 20.0f);
    L.v[0] = t * t;
    L.v[1] = 0.25f * L.v[0];
    L.v[2] = 4.0f * L.v[0];
    L.v[3] = L.v[2];
    {
        const float a = std::clamp(std::isfinite(p.ellipse) ? p.ellipse : 1.0f, 0.67f, 1.5f), e = p.eta;
        L.eta1 = a == 1.0f ? e : std::max(1.05f, 2 * (e - 1) * a * a - e + 2);
        L.eta2 = a == 1.0f ? e : std::max(1.05f, 2 * (e - 1) / (a * a) - e + 2);
    }
    L.s = std::sqrt(kPi / 8.0f) * (0.265f * bn + 1.194f * bn * bn + 5.372f * std::pow(bn, 22.0f));
    L.sin2k[0] = std::sin(p.alpha);
    L.cos2k[0] = std::sqrt(std::max(0.0f, 1.0f - L.sin2k[0] * L.sin2k[0]));
    for (int k = 1; k < 3; ++k) {
        L.sin2k[std::size_t(k)] = 2 * L.cos2k[std::size_t(k - 1)] * L.sin2k[std::size_t(k - 1)];
        L.cos2k[std::size_t(k)] = L.cos2k[std::size_t(k - 1)] * L.cos2k[std::size_t(k - 1)] - L.sin2k[std::size_t(k - 1)] * L.sin2k[std::size_t(k - 1)];
    }
    return L;
}

namespace detail {
// Modified Bessel function of the first kind, order 0 (series; exact to float for x < 12).
inline float bessel_i0(float x) {
    float val = 0, x2i = 1, ifact = 1;
    int i4 = 1;
    for (int i = 0; i < 10; ++i) {
        if (i > 1) ifact *= float(i);
        val += x2i / (float(i4) * ifact * ifact);
        x2i *= x * x;
        i4 *= 4;
    }
    return val;
}
inline float log_bessel_i0(float x) {
    if (x > 12) return x + 0.5f * (-std::log(2 * kPi) + std::log(1 / x) + 1 / (8 * x));
    return std::log(bessel_i0(x));
}
// d'Eon 2011 longitudinal scattering, numerically stable for small variances.
inline float mp(float cos_i, float cos_o, float sin_i, float sin_o, float v) {
    const float a = cos_i * cos_o / v, b = sin_i * sin_o / v;
    if (v <= 0.1f) return std::exp(log_bessel_i0(a) - b - 1 / v + 0.6931f + std::log(1 / (2 * v)));
    return std::exp(-b) * bessel_i0(a) / (std::sinh(1 / v) * 2 * v);
}
inline float fresnel(float cos_i, float eta) {
    cos_i = std::clamp(cos_i, -1.0f, 1.0f);
    if (cos_i < 0) eta = 1 / eta, cos_i = -cos_i;
    const float sin_t = std::sqrt(std::max(0.0f, 1 - cos_i * cos_i)) / eta;
    if (sin_t >= 1) return 1;
    const float cos_t = std::sqrt(std::max(0.0f, 1 - sin_t * sin_t));
    const float rpar = (eta * cos_i - cos_t) / (eta * cos_i + cos_t), rper = (cos_i - eta * cos_t) / (cos_i + eta * cos_t);
    return 0.5f * (rpar * rpar + rper * rper);
}
inline float logistic(float x, float s) {
    x = std::abs(x);
    const float e = std::exp(-x / s);
    return e / (s * (1 + e) * (1 + e));
}
inline float logistic_cdf(float x, float s) { return 1 / (1 + std::exp(-x / s)); }
inline float trimmed_logistic(float x, float s, float a, float b) {
    return logistic(x, s) / (logistic_cdf(b, s) - logistic_cdf(a, s));
}
inline float wrap_pi(float x) {
    while (x > kPi) x -= 2 * kPi;
    while (x < -kPi) x += 2 * kPi;
    return x;
}
} // namespace detail

// The fibre's reference normal: a fixed unit vector normal to t, so ellipse_angle is measured
// from the same direction wherever the fibre points.
[[nodiscard]] inline math::Vec3 reference_normal(math::Vec3 t) {
    const math::Vec3 up = std::abs(t.y) < 0.9f ? math::Vec3{0, 1, 0} : math::Vec3{1, 0, 0};
    const math::Vec3 n = math::cross(t, up);
    const float l = math::length(n);
    return l > 1e-6f ? n * (1 / l) : math::Vec3{0, 0, 1};
}

// Attenuations A_p for a ray hitting the fibre at h with longitudinal angle cos_theta_o.
[[nodiscard]] inline std::array<Rgb, kLobes> attenuation(const Lobes& L, float cos_theta_o, float sin_theta_o, float h,
                                                         float& gamma_o, float& gamma_t) {
    const float eta = L.p.eta;
    const float sin_theta_t = sin_theta_o / eta, cos_theta_t = std::sqrt(std::max(0.0f, 1 - sin_theta_t * sin_theta_t));
    const float etap = std::sqrt(std::max(0.0f, eta * eta - sin_theta_o * sin_theta_o)) / std::max(cos_theta_o, 1e-5f);
    const float sin_gamma_t = std::clamp(h / etap, -1.0f, 1.0f);
    const float cos_gamma_t = std::sqrt(1 - sin_gamma_t * sin_gamma_t);
    gamma_o = std::asin(std::clamp(h, -1.0f, 1.0f));
    gamma_t = std::asin(sin_gamma_t);
    const float len = 2 * cos_gamma_t / std::max(cos_theta_t, 1e-5f);
    const Rgb T = exp(L.p.sigma_a * -len);
    const float cos_gamma_o = std::sqrt(std::max(0.0f, 1 - h * h));
    const float f = detail::fresnel(cos_theta_o * cos_gamma_o, eta);
    std::array<Rgb, kLobes> ap;
    ap[0] = Rgb{f, f, f};
    ap[1] = T * ((1 - f) * (1 - f));
    ap[2] = ap[1] * T * f;
    const Rgb tf = T * f;
    ap[3] = ap[2] * tf / Rgb{1 - tf.r, 1 - tf.g, 1 - tf.b};
    return ap;
}

// f(wo, wi) * |cos theta_i|: the radiance scattered toward `wo` per unit irradiance arriving
// from `wi` perpendicular to it, as a shading loop wants it (sum over lights of this times the
// light's radiance). wo, wi point away from the fibre; t is the unit fibre tangent.
[[nodiscard]] inline Rgb eval(const Lobes& L, math::Vec3 t, math::Vec3 wo, math::Vec3 wi, float h) {
    const float sin_o = std::clamp(math::dot(wo, t), -1.0f, 1.0f), sin_i = std::clamp(math::dot(wi, t), -1.0f, 1.0f);
    const float cos_o = std::sqrt(std::max(0.0f, 1 - sin_o * sin_o)), cos_i = std::sqrt(std::max(0.0f, 1 - sin_i * sin_i));
    // Azimuth difference: both directions projected onto the plane normal to t.
    const math::Vec3 po = wo - t * sin_o, pi = wi - t * sin_i;
    const float lo = math::length(po), li = math::length(pi);
    float phi = 0;
    if (lo > 1e-6f && li > 1e-6f) {
        const math::Vec3 a = po * (1 / lo), b = pi * (1 / li);
        // Signed angle from a to b about t.
        phi = std::atan2(math::dot(math::cross(a, b), t), std::clamp(math::dot(a, b), -1.0f, 1.0f));
    }
    float gamma_o = 0, gamma_t = 0;
    const std::array<Rgb, kLobes> ap = attenuation(L, cos_o, sin_o, h, gamma_o, gamma_t);
    // Elliptical fibre (ADR-1136): TRT refracts with the index of the half azimuth phi_h of wo and
    // wi relative to the major axis (Marschner 2003 eq. 12-13); R and TT keep the round fibre's.
    float gamma_t_trt = gamma_t;
    if (L.eta1 != L.eta2 && lo > 1e-6f && li > 1e-6f) {
        const math::Vec3 n0 = reference_normal(t), n1 = math::cross(t, n0);
        const math::Vec3 hv = po * (1 / lo) + pi * (1 / li);
        const float phi_h = math::length(hv) > 1e-5f ? std::atan2(math::dot(hv, n1), math::dot(hv, n0))
                                                     : std::atan2(math::dot(po, n1), math::dot(po, n0)) + 0.5f * kPi;
        const float c2 = std::cos(2 * (phi_h - L.p.ellipse_angle));
        const float eta_h = 0.5f * ((L.eta1 + L.eta2) + c2 * (L.eta1 - L.eta2));
        const float etap = std::sqrt(std::max(0.0f, eta_h * eta_h - sin_o * sin_o)) / std::max(cos_o, 1e-5f);
        gamma_t_trt = std::asin(std::clamp(h / std::max(etap, 1e-5f), -1.0f, 1.0f));
    }
    Rgb sum{};
    for (int p = 0; p < 3; ++p) {
        // Cuticle tilt: R is shifted by -2 alpha, TT by +alpha, TRT by +4 alpha.
        float so = 0, co = 0;
        if (p == 0) so = sin_o * L.cos2k[1] - cos_o * L.sin2k[1], co = cos_o * L.cos2k[1] + sin_o * L.sin2k[1];
        else if (p == 1) so = sin_o * L.cos2k[0] + cos_o * L.sin2k[0], co = cos_o * L.cos2k[0] - sin_o * L.sin2k[0];
        else so = sin_o * L.cos2k[2] + cos_o * L.sin2k[2], co = cos_o * L.cos2k[2] - sin_o * L.sin2k[2];
        co = std::abs(co);
        const float m = detail::mp(cos_i, co, sin_i, so, L.v[std::size_t(p)]);
        const float gt = p == 2 ? gamma_t_trt : gamma_t;
        const float dphi = detail::wrap_pi(phi - (2 * float(p) * gt - 2 * gamma_o + float(p) * kPi));
        const float n = detail::trimmed_logistic(dphi, L.s, -kPi, kPi);
        sum = sum + ap[std::size_t(p)] * (m * n);
    }
    sum = sum + ap[3] * (detail::mp(cos_i, cos_o, sin_i, sin_o, L.v[3]) / (2 * kPi));
    return sum; // f * |cos theta_i| (the 1/|cos theta_i| of the BSDF cancels the projection)
}

// Average over h of eval (Gauss-Legendre in h): the response of a whole fibre seen at a
// distance where it is narrower than a pixel. 8 nodes are within 1 % of a fine quadrature;
// `fast` takes 4 (a few % off at grazing, a factor 2 cheaper).
[[nodiscard]] inline Rgb eval_wide(const Lobes& L, math::Vec3 t, math::Vec3 wo, math::Vec3 wi, bool fast = false) {
    static constexpr float x[4] = {0.1834346425f, 0.5255324099f, 0.7966664774f, 0.9602898565f};
    static constexpr float w[4] = {0.3626837834f, 0.3137066459f, 0.2223810345f, 0.1012285363f};
    static constexpr float x4[2] = {0.3399810436f, 0.8611363116f};
    static constexpr float w4[2] = {0.6521451549f, 0.3478548451f};
    Rgb s{};
    if (fast)
        for (int k = 0; k < 2; ++k) s = s + (eval(L, t, wo, wi, x4[k]) + eval(L, t, wo, wi, -x4[k])) * w4[k];
    else
        for (int k = 0; k < 4; ++k) s = s + (eval(L, t, wo, wi, x[k]) + eval(L, t, wo, wi, -x[k])) * w[k];
    return s * 0.5f;
}

} // namespace gamut::groom::fibre
