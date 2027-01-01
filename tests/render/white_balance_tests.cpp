// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/render/white_balance.hpp"

#include <array>
#include <cmath>
#include <ostream>

using namespace gamut::render;

namespace {
using V3 = std::array<float, 3>;
// Not named apply: std::array arguments make ADL find std::apply, which libc++ then picks.
V3 mul(const WhiteBalanceMatrix& m, V3 c) {
    return {m[0] * c[0] + m[1] * c[1] + m[2] * c[2], m[3] * c[0] + m[4] * c[1] + m[5] * c[2],
            m[6] * c[0] + m[7] * c[1] + m[8] * c[2]};
}
// Linear sRGB of a blackbody at `kelvin` with luminance Y = 1.
V3 blackbody_rgb(float kelvin) {
    const auto xy = planckian_xy(kelvin);
    const float X = xy[0] / xy[1], Y = 1.0f, Z = (1.0f - xy[0] - xy[1]) / xy[1];
    return {3.2404542f * X - 1.5371385f * Y - 0.4985314f * Z, -0.9692660f * X + 1.8760108f * Y + 0.0415560f * Z,
            0.0556434f * X - 0.2040259f * Y + 1.0572252f * Z};
}
float luma(V3 c) { return 0.2126729f * c[0] + 0.7151522f * c[1] + 0.0721750f * c[2]; }
} // namespace

TEST_CASE("white balance: 6500 K and no tint is exactly the identity") {
    CHECK(white_balance_is_identity(6500.0f, 0.0f));
    const auto m = white_balance_matrix(6500.0f, 0.0f);
    const WhiteBalanceMatrix id{1, 0, 0, 0, 1, 0, 0, 0, 1};
    for (int i = 0; i < 9; ++i) CHECK(m[i] == id[i]);
    CHECK_FALSE(white_balance_is_identity(3200.0f, 0.0f));
    CHECK_FALSE(white_balance_is_identity(6500.0f, 0.2f));
}

TEST_CASE("white balance: Planckian locus matches published chromaticities") {
    // CIE illuminant A is a 2856 K Planckian radiator at xy (0.44757, 0.40745).
    const auto a = planckian_xy(2856.0f);
    CHECK(a[0] == doctest::Approx(0.44757f).epsilon(0.002));
    CHECK(a[1] == doctest::Approx(0.40745f).epsilon(0.002));
}

TEST_CASE("white balance: a light at the balance temperature renders neutral") {
    // Tungsten balances sit on the Planckian locus: a bulb at the balance is exactly neutral.
    for (float k : {1900.0f, 2700.0f, 3000.0f}) {
        const V3 out = mul(white_balance_matrix(k, 0.0f), blackbody_rgb(k));
        CHECK(out[0] == doctest::Approx(1.0f).epsilon(0.002));
        CHECK(out[1] == doctest::Approx(1.0f).epsilon(0.002));
        CHECK(out[2] == doctest::Approx(1.0f).epsilon(0.002));
    }
    // Higher balances track daylight (slightly green of a blackbody): within a few percent.
    for (float k : {4000.0f, 9000.0f}) {
        const V3 out = mul(white_balance_matrix(k, 0.0f), blackbody_rgb(k));
        CHECK(out[0] == doctest::Approx(out[1]).epsilon(0.06));
        CHECK(out[2] == doctest::Approx(out[1]).epsilon(0.06));
        CHECK(luma(out) == doctest::Approx(1.0f).epsilon(0.03));
    }
    // And the balance is continuous through 6500 K.
    const auto a = white_balance_matrix(6499.0f, 0.0f), b = white_balance_matrix(6501.0f, 0.0f);
    for (int i = 0; i < 9; ++i) CHECK(a[i] == doctest::Approx(b[i]).epsilon(0.001));
}

TEST_CASE("white balance: warm balance cools the image and keeps white luminance") {
    const auto m = white_balance_matrix(3600.0f, 0.0f);
    const V3 white = mul(m, {1.0f, 1.0f, 1.0f});
    CHECK(white[2] > white[0]); // D65 white goes blue under a tungsten balance
    CHECK(luma(white) == doctest::Approx(1.0f).epsilon(0.05));
    // A 2700 K bulb stays warmer than neutral under a 3600 K balance (partial adaptation).
    const V3 bulb = mul(m, blackbody_rgb(2700.0f));
    CHECK(bulb[0] > bulb[2]);
}

TEST_CASE("white balance: tint moves along green-magenta and inputs are sanitised") {
    const V3 magenta = mul(white_balance_matrix(6500.0f, 1.0f), {1.0f, 1.0f, 1.0f});
    CHECK(magenta[1] < magenta[0]);
    CHECK(magenta[1] < magenta[2]);
    const V3 green = mul(white_balance_matrix(6500.0f, -1.0f), {1.0f, 1.0f, 1.0f});
    CHECK(green[1] > green[0]);
    const auto nan = white_balance_matrix(NAN, NAN);
    for (float v : nan) CHECK(std::isfinite(v));
    const auto lo = white_balance_matrix(100.0f, 0.0f), hi = white_balance_matrix(1667.0f, 0.0f);
    for (int i = 0; i < 9; ++i) CHECK(lo[i] == hi[i]);
}
