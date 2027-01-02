// SPDX-License-Identifier: Apache-2.0
// GNM's learned PCA -> OpenXR expression mapper in C++ (ADR-2633) against Google's LiteRT outputs
// (tests/data/anatomy/gnm_expression_mapper_reference.bin, written by
// tools/anatomy/bake_gnm_expression_mapper.py: 32 random PCA vectors, the zero vector and the 90
// tracked frames of gnm_capture_clip01.gnmcap, with LiteRT's outputs for each).
#include "gamut/anatomy/gnm_capture.hpp"
#include "gamut/anatomy/gnm_head.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
namespace gnm = gamut::anatomy::gnm;

namespace {

std::string read_file(const std::string& rel) {
    std::ifstream f(std::string(GAMUT_SOURCE_DIR) + rel, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

struct Reference {
    std::uint32_t n{0}, ni{0}, no{0};
    std::vector<float> in, out;
};

Reference load_reference() {
    const std::string b = read_file("/tests/data/anatomy/gnm_expression_mapper_reference.bin");
    Reference r;
    REQUIRE(b.size() > 20);
    REQUIRE(b.compare(0, 8, "GNMXREF1") == 0);
    std::memcpy(&r.n, b.data() + 8, 4);
    std::memcpy(&r.ni, b.data() + 12, 4);
    std::memcpy(&r.no, b.data() + 16, 4);
    REQUIRE(b.size() == 20 + 4ull * r.n * (r.ni + r.no));
    r.in.resize(std::size_t(r.n) * r.ni);
    r.out.resize(std::size_t(r.n) * r.no);
    std::memcpy(r.in.data(), b.data() + 20, r.in.size() * 4);
    std::memcpy(r.out.data(), b.data() + 20 + r.in.size() * 4, r.out.size() * 4);
    return r;
}

std::size_t facs_index(std::string_view name) {
    const auto names = gnm::expression_names();
    return std::size_t(std::find(names.begin(), names.end(), name) - names.begin());
}

} // namespace

TEST_CASE("gnm mapper: the C++ forward pass reproduces Google's LiteRT outputs") {
    const Reference r = load_reference();
    REQUIRE(r.ni == gnm::kPcaExpressionCount);
    const auto names = gnm::expression_mapper_output_names();
    REQUIRE(names.size() == r.no);
    std::vector<std::size_t> idx;
    for (const auto& n : names) {
        idx.push_back(facs_index(n));
        CHECK_MESSAGE(idx.back() < gnm::kExpressionCount, n); // every mapper output is a GNM FACS shape
    }
    double worst = 0;
    for (std::uint32_t c = 0; c < r.n; ++c) {
        const std::vector<float> w = gnm::facs_from_pca_mapper({r.in.data() + std::size_t(c) * r.ni, r.ni});
        REQUIRE(w.size() == gnm::kExpressionCount);
        for (std::uint32_t k = 0; k < r.no; ++k)
            worst = std::max(worst, double(std::abs(w[idx[k]] - r.out[std::size_t(c) * r.no + k])));
    }
    MESSAGE("mapper vs LiteRT over " << r.n << " inputs: max |diff| " << worst);
    CHECK(worst < 1e-5);
}

TEST_CASE("gnm mapper: outputs are bounded and finite for any input") {
    std::vector<float> p(gnm::kPcaExpressionCount, 0.0f);
    for (float scale : {0.0f, 5.0f, 50.0f, 1e6f}) {
        for (std::size_t k = 0; k < p.size(); ++k) p[k] = scale * float((k * 37 % 11) - 5) / 5.0f;
        for (const float w : gnm::facs_from_pca_mapper(p)) CHECK((std::isfinite(w) && w >= 0.0f && w <= 1.0f));
    }
    p.assign(p.size(), std::numeric_limits<float>::quiet_NaN()); // non-finite inputs read as 0
    CHECK(gnm::facs_from_pca_mapper(p) == gnm::facs_from_pca_mapper(std::vector<float>(p.size(), 0.0f)));
    CHECK(gnm::facs_from_pca_mapper({}).size() == gnm::kExpressionCount);
}

TEST_CASE("gnm mapper: facs_pca_residual is the residual facs_from_pca reports") {
    const Reference r = load_reference();
    for (std::uint32_t c : {40u, 60u, 100u}) {
        const std::span<const float> pca{r.in.data() + std::size_t(c) * r.ni, r.ni};
        const gnm::FacsFromPca fit = gnm::facs_from_pca(pca);
        CHECK(gnm::facs_pca_residual(fit.weights, pca) == doctest::Approx(fit.residual_m).epsilon(1e-9));
        // The fit minimises that distance, so the mapper's pose can be no closer (to the fit's
        // convergence tolerance).
        CHECK(gnm::facs_pca_residual(gnm::facs_from_pca_mapper(pca), pca) >= fit.residual_m - 1e-6);
    }
    CHECK(gnm::facs_pca_residual(std::vector<float>(gnm::kExpressionCount, 0.0f), {}) == 0.0);
}

TEST_CASE("gnm mapper: on a real GMR take, mapper and fit compared") {
    const gnm::CaptureParse p = gnm::parse_capture_track(read_file("/tests/data/anatomy/gnm_capture_clip01.gnmcap"));
    REQUIRE_MESSAGE(p.track, p.error);
    gnm::CaptureSolveOptions om, of;
    om.pca_to_facs = gnm::PcaToFacs::Mapper;
    of.pca_to_facs = gnm::PcaToFacs::Fit;
    const gnm::SolvedCapture m = gnm::solve_capture(*p.track, om);
    const gnm::SolvedCapture f = gnm::solve_capture(*p.track, of);
    double diff = 0;
    std::size_t n = 0;
    for (std::size_t i = 0; i < m.frames.size(); ++i)
        for (std::size_t e = 0; e < gnm::kExpressionCount; ++e, ++n) diff += std::abs(m.frames[i].facs[e] - f.frames[i].facs[e]);
    MESSAGE("mapper: PCA residual mean " << m.stats.mean_facs_residual_m * 1e3 << " mm max " << m.stats.max_facs_residual_m * 1e3
                                         << " mm, jitter raw " << m.stats.jitter_raw << " smoothed " << m.stats.jitter_smoothed
                                         << ", " << m.stats.solve_ms_per_frame << " ms/frame");
    MESSAGE("fit:    PCA residual mean " << f.stats.mean_facs_residual_m * 1e3 << " mm max " << f.stats.max_facs_residual_m * 1e3
                                         << " mm, jitter raw " << f.stats.jitter_raw << " smoothed " << f.stats.jitter_smoothed
                                         << ", " << f.stats.solve_ms_per_frame << " ms/frame");
    MESSAGE("mean |mapper - fit| per FACS channel (smoothed): " << diff / double(n));
    CHECK(f.stats.mean_facs_residual_m <= m.stats.mean_facs_residual_m + 1e-6);
    // Measured: mapper mean 1.64 mm, max 3.07 mm; fit mean 1.44 mm, max 2.28 mm.
    CHECK(m.stats.mean_facs_residual_m < 2e-3);
    CHECK(m.stats.max_facs_residual_m < 4e-3);
    CHECK(m.stats.jitter_smoothed < m.stats.jitter_raw);
}
