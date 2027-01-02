// SPDX-License-Identifier: Apache-2.0
// GNM Head full identity space (ADR-2630): the HEAD variant's 253-coefficient identities, GNM's
// semantic sampler decoders, OpenXR <-> PCA expression conversion, landmarks, vertex groups,
// mirroring and the anatomy checks, against tests/data/anatomy/gnm_head_full_reference.bin
// (tools/anatomy/bake_gnm_head.py --full-reference, from google/GNM's own NumPy/Keras code).
#include "gamut/anatomy/gnm_head.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <numeric>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
namespace gnm = gamut::anatomy::gnm;
using math::Vec3;

namespace {

struct FullCase {
    std::vector<float> identity; // HEAD order
    std::vector<float> rotation; // 4 x 3
    std::vector<Vec3> vertices;  // every stride-th source vertex
    std::vector<Vec3> landmarks; // 68
};

struct FullReference {
    std::uint32_t stride{0};
    std::vector<FullCase> cases;
    std::vector<float> z, idc, id_out, exc, ex_out; // sampler
    std::vector<float> facs, pca;                    // converter
};

const FullReference& full_reference() {
    static const FullReference cached = [] {
        std::ifstream f(std::string(GAMUT_SOURCE_DIR) + "/tests/data/anatomy/gnm_head_full_reference.bin", std::ios::binary);
        REQUIRE(f.good());
        const std::vector<char> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        REQUIRE(b.size() > 16);
        REQUIRE(std::memcmp(b.data(), "GGNF", 4) == 0);
        std::size_t at = 4;
        const auto u32 = [&] {
            std::uint32_t v;
            std::memcpy(&v, b.data() + at, 4);
            at += 4;
            return v;
        };
        const auto floats = [&](std::size_t n) {
            std::vector<float> v(n);
            std::memcpy(v.data(), b.data() + at, n * 4);
            at += n * 4;
            return v;
        };
        const auto vecs = [&](std::size_t n) {
            const std::vector<float> v = floats(n * 3);
            std::vector<Vec3> o(n);
            for (std::size_t i = 0; i < n; ++i) o[i] = {v[i * 3], v[i * 3 + 1], v[i * 3 + 2]};
            return o;
        };
        FullReference r;
        const std::uint32_t ncase = u32(), nid = u32();
        r.stride = u32();
        REQUIRE(nid == gnm::kIdentityCount);
        const std::size_t nsrc = gnm::info().source_vertices;
        for (std::uint32_t c = 0; c < ncase; ++c) {
            FullCase fc;
            fc.identity = floats(nid);
            fc.rotation = floats(gnm::kJointCount * 3);
            fc.vertices = vecs((nsrc + r.stride - 1) / r.stride);
            fc.landmarks = vecs(gnm::kLandmarkCount);
            r.cases.push_back(std::move(fc));
        }
        const std::uint32_t ns = u32();
        REQUIRE(ns == 3);
        r.z = floats(ns * gnm::kSamplerLatent);
        r.idc = floats(ns * 6);
        r.id_out = floats(ns * nid);
        r.exc = floats(ns * gnm::kSamplerExpressionLabels);
        r.ex_out = floats(ns * gnm::kPcaExpressionCount);
        const std::uint32_t nc = u32();
        REQUIRE(nc == 2);
        r.facs = floats(nc * gnm::kExpressionCount);
        r.pca = floats(nc * gnm::kPcaExpressionCount);
        REQUIRE(at == b.size());
        return r;
    }();
    return cached;
}

double rms(std::span<const Vec3> a, std::span<const Vec3> b) {
    double s = 0;
    for (std::size_t i = 0; i < a.size(); ++i) s += double(math::dot(a[i] - b[i], a[i] - b[i]));
    return std::sqrt(s / double(a.size()));
}

} // namespace

TEST_CASE("gnm full: identity order is the OpenXR set then the HEAD variant's other components") {
    const auto names = gnm::identity_names();
    REQUIRE(names.size() == gnm::kIdentityCount);
    CHECK(names[0] == "head_000");
    CHECK(names[112] == "head_112");
    CHECK(names[113] == "eyes_000");
    CHECK(names[116] == "teeth_000");
    CHECK(names[125] == "teeth_009");
    CHECK(names[126] == "head_113");
    CHECK(names[182] == "head_169");
    CHECK(names[183] == "teeth_010");
    CHECK(names[252] == "teeth_079");
    const auto hv = gnm::head_variant_index();
    REQUIRE(hv.size() == gnm::kIdentityCount);
    std::vector<std::uint32_t> sorted(hv.begin(), hv.end());
    std::sort(sorted.begin(), sorted.end());
    for (std::uint32_t i = 0; i < sorted.size(); ++i) CHECK(sorted[i] == i); // a permutation
    CHECK(hv[113] == 170); // eyes_000 follows head_169 in HEAD order
    std::vector<float> x(gnm::kIdentityCount);
    std::iota(x.begin(), x.end(), 1.0f);
    const std::vector<float> h = gnm::identity_to_head_variant(x);
    CHECK(gnm::identity_from_head_variant(h) == x);
}

TEST_CASE("gnm full: 253-coefficient identities match GNM's HEAD variant forward pass and landmarks") {
    const FullReference& ref = full_reference();
    REQUIRE(ref.cases.size() >= 2);
    for (std::size_t c = 0; c < ref.cases.size(); ++c) {
        CAPTURE(c);
        const FullCase& fc = ref.cases[c];
        gnm::Params p;
        p.identity = gnm::identity_from_head_variant(fc.identity);
        for (std::size_t j = 0; j < gnm::kJointCount; ++j) p.rotation[j] = {fc.rotation[j * 3], fc.rotation[j * 3 + 1], fc.rotation[j * 3 + 2]};
        const std::vector<Vec3> v = gnm::evaluate(p);
        double worst = 0, sum = 0;
        for (std::size_t i = 0; i < fc.vertices.size(); ++i) {
            const double d = math::length(v[i * ref.stride] - fc.vertices[i]);
            worst = std::max(worst, d), sum += d;
        }
        const double mean = sum / double(fc.vertices.size());
        MESSAGE("HEAD case " << c << ": mean " << mean * 1e3 << " mm, max " << worst * 1e3 << " mm");
        // 8-bit identity bases: case 1 uses two standard deviations on all 253 components.
        CHECK(worst < 4e-4);
        CHECK(mean < 1.5e-4);
        const std::vector<Vec3> lm = gnm::landmarks(v);
        REQUIRE(lm.size() == gnm::kLandmarkCount);
        double lw = 0;
        for (std::size_t i = 0; i < lm.size(); ++i) lw = std::max(lw, double(math::length(lm[i] - fc.landmarks[i])));
        MESSAGE("landmarks max " << lw * 1e3 << " mm");
        CHECK(lw < 4e-4);
    }
}

TEST_CASE("gnm full: the semantic sampler decoders match GNM's Keras decoders") {
    const FullReference& ref = full_reference();
    double wi = 0, we = 0, si = 0, se = 0;
    for (std::size_t c = 0; c < 3; ++c) {
        const std::span<const float> z(ref.z.data() + c * gnm::kSamplerLatent, gnm::kSamplerLatent);
        gnm::IdentityCondition cond;
        for (int k = 0; k < 2; ++k) cond.gender[std::size_t(k)] = ref.idc[c * 6 + std::size_t(k)];
        for (int k = 0; k < 4; ++k) cond.ethnicity[std::size_t(k)] = ref.idc[c * 6 + 2 + std::size_t(k)];
        const std::vector<float> id = gnm::identity_to_head_variant(gnm::decode_identity(z, cond));
        REQUIRE(id.size() == gnm::kIdentityCount);
        for (std::size_t i = 0; i < id.size(); ++i) {
            const double r = ref.id_out[c * gnm::kIdentityCount + i];
            wi = std::max(wi, std::abs(id[i] - r)), si = std::max(si, std::abs(r));
        }
        const std::span<const float> labels(ref.exc.data() + c * gnm::kSamplerExpressionLabels, gnm::kSamplerExpressionLabels);
        const std::vector<float> ex = gnm::decode_pca_expression(z, labels);
        REQUIRE(ex.size() == gnm::kPcaExpressionCount);
        for (std::size_t i = 0; i < ex.size(); ++i) {
            const double r = ref.ex_out[c * gnm::kPcaExpressionCount + i];
            we = std::max(we, std::abs(ex[i] - r)), se = std::max(se, std::abs(r));
        }
    }
    MESSAGE("identity decoder max error " << wi << " (outputs up to " << si << "), expression " << we << " (up to " << se << ")");
    CHECK(wi < 1e-3 * std::max(1.0, si));
    CHECK(we < 1e-3 * std::max(1.0, se));
}

TEST_CASE("gnm full: sampling is deterministic per seed and follows its condition") {
    const auto a = gnm::sampler_latent(7), b = gnm::sampler_latent(7), c = gnm::sampler_latent(8);
    CHECK(a == b);
    CHECK(a != c);
    double m = 0, s = 0;
    for (std::uint64_t seed = 0; seed < 64; ++seed)
        for (const float x : gnm::sampler_latent(seed)) m += x, s += double(x) * x;
    m /= 64.0 * 64, s = s / (64.0 * 64) - m * m;
    CHECK(std::abs(m) < 0.06);
    CHECK(std::abs(s - 1.0) < 0.1);
    gnm::IdentityCondition f, mcond;
    f.gender = {1, 0}, mcond.gender = {0, 1};
    CHECK(gnm::sample_identity(f, 3) == gnm::sample_identity(f, 3));
    CHECK(gnm::sample_identity(f, 3) != gnm::sample_identity(mcond, 3));
    const auto w = gnm::sample_expression(std::vector<float>(gnm::kSamplerExpressionLabels, 0.05f), 11);
    REQUIRE(w.size() == gnm::kExpressionCount);
    for (const float x : w) CHECK((x >= 0.0f && x <= 1.0f));
}

TEST_CASE("gnm full: OpenXR -> PCA matches GNM's converter, and PCA -> FACS is bounded and measured") {
    const FullReference& ref = full_reference();
    for (std::size_t c = 0; c < 2; ++c) {
        const std::span<const float> facs(ref.facs.data() + c * gnm::kExpressionCount, gnm::kExpressionCount);
        const std::vector<float> pca = gnm::pca_from_facs(facs);
        REQUIRE(pca.size() == gnm::kPcaExpressionCount);
        double w = 0, s = 0;
        for (std::size_t i = 0; i < pca.size(); ++i) {
            const double r = ref.pca[c * gnm::kPcaExpressionCount + i];
            w = std::max(w, std::abs(pca[i] - r)), s = std::max(s, std::abs(r));
        }
        MESSAGE("case " << c << ": OpenXR->PCA max error " << w << " (coefficients up to " << s << ")");
        CHECK(w < 2e-3 * std::max(1.0, s));
        // Round trip: FACS -> PCA -> FACS recovers a shape close to the original.
        const gnm::FacsFromPca back = gnm::facs_from_pca(pca);
        REQUIRE(back.weights.size() == gnm::kExpressionCount);
        for (const float x : back.weights) CHECK((x >= 0.0f && x <= 1.0f));
        gnm::Params p0, p1;
        p0.expression.assign(facs.begin(), facs.end());
        p1.expression = back.weights;
        const auto v0 = gnm::evaluate(p0), v1 = gnm::evaluate(p1);
        const auto mask = gnm::group_vertices("skin");
        double e = 0;
        for (const std::uint32_t v : mask) e += double(math::dot(v0[v] - v1[v], v0[v] - v1[v]));
        e = std::sqrt(e / double(mask.size()));
        MESSAGE("round trip: reported residual " << back.residual_m * 1e3 << " mm, skin RMS " << e * 1e3 << " mm");
        CHECK(back.residual_m < 2e-3);
        CHECK(e < 3e-3); // every FACS weight uniform in 0..1: GNM's PCA basis does not span them exactly
    }
    // Zero PCA is the neutral face with zero residual.
    const gnm::FacsFromPca z = gnm::facs_from_pca(std::vector<float>(gnm::kPcaExpressionCount, 0.0f));
    for (const float x : z.weights) CHECK(x == 0.0f);
    CHECK(z.residual_m < 1e-9);
    // Sampled expressions: the residual reported is the measured masked-vertex RMS.
    std::vector<float> labels(gnm::kSamplerExpressionLabels, 0.0f);
    labels[5] = 1.0f; // happy
    const std::vector<float> pca = gnm::decode_pca_expression(gnm::sampler_latent(1), labels);
    const auto t0 = std::chrono::steady_clock::now();
    const gnm::FacsFromPca r = gnm::facs_from_pca(pca);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("sampled happy: residual " << r.residual_m * 1e3 << " mm RMS, solve " << ms << " ms");
    CHECK(r.residual_m > 0);
    CHECK(r.residual_m < 5e-3);
}

TEST_CASE("gnm full: vertex groups and landmarks are GNM's") {
    CHECK(gnm::group_names().size() == 46);
    const auto skin = gnm::group_vertices("skin");
    CHECK(skin.size() > 10000);
    CHECK(gnm::in_group("skin", skin.front()));
    CHECK(gnm::group_vertices("nope").empty());
    CHECK(gnm::landmark_definitions().size() == gnm::kLandmarkCount);
    const auto v = gnm::evaluate({});
    const auto lm = gnm::landmarks(v);
    // iBUG 68: 36/45 are the outer eye corners; the subject's right eye (36) is at -x in GNM.
    CHECK(lm[36].x < 0.0f);
    CHECK(lm[45].x > 0.0f);
    CHECK(lm[30].z > lm[36].z); // nose tip in front of the eyes
    CHECK(lm[8].y < lm[57].y);  // chin below the lower lip
}

TEST_CASE("gnm full: mirroring identities and expressions is geometric") {
    const auto mi = gnm::mirror_indices();
    REQUIRE(mi.size() == gnm::info().source_vertices);
    for (std::size_t i = 0; i < mi.size(); ++i) REQUIRE(mi[mi[i]] == i);
    // Expression partners are an involution and mirror the shape: the mirrored weights give the
    // mirror image of the original shape up to GNM's own (small) template asymmetry.
    const auto em = gnm::expression_mirror();
    REQUIRE(em.size() == gnm::kExpressionCount);
    for (std::size_t i = 0; i < em.size(); ++i) REQUIRE(em[std::size_t(em[i])] == int(i));
    CHECK(gnm::expression_names()[std::size_t(em[std::size_t(gnm::expression_index("eyes_look_left_l"))])] == "eyes_look_right_r");
    CHECK(em[std::size_t(gnm::expression_index("tongue_left"))] == gnm::expression_index("tongue_right"));
    const auto neutral = gnm::evaluate({});
    const auto mirrored = [&](const std::vector<Vec3>& v) {
        std::vector<Vec3> m(v.size());
        for (std::size_t i = 0; i < v.size(); ++i) m[i] = {-v[mi[i]].x, v[mi[i]].y, v[mi[i]].z};
        return m;
    };
    const double base = rms(mirrored(neutral), neutral);
    int checked = 0;
    for (std::size_t e = 0; e < gnm::kExpressionCount; ++e) {
        if (em[e] == int(e)) continue;
        gnm::Params a, b;
        a.expression.assign(gnm::kExpressionCount, 0.0f);
        a.expression[e] = 1.0f;
        b.expression = gnm::mirror_expression(a.expression);
        const auto va = gnm::evaluate(a), vb = gnm::evaluate(b);
        std::vector<Vec3> da(va.size()), db(vb.size());
        for (std::size_t i = 0; i < va.size(); ++i) da[i] = va[i] - neutral[i], db[i] = vb[i] - neutral[i];
        double num = 0, den = 0;
        for (std::size_t i = 0; i < da.size(); ++i) {
            const Vec3 m{-da[mi[i]].x, da[mi[i]].y, da[mi[i]].z};
            num += double(math::dot(m - db[i], m - db[i])), den += double(math::dot(db[i], db[i]));
        }
        CAPTURE(gnm::expression_names()[e]);
        CHECK(std::sqrt(num / std::max(den, 1e-20)) < 0.35); // relative to the shape's own motion
        ++checked;
    }
    CHECK(checked >= 40);
    // Identities: mirror() is the least-squares mirror; symmetrize() is its own mirror's fixed point
    // up to the basis' lack of mirror closure, which mirror_identity_residual measures.
    // A random 1-sigma identity over all 253 components (many are individually asymmetric).
    const std::vector<float> za = gnm::sampler_latent(101), zb = gnm::sampler_latent(102), zc = gnm::sampler_latent(103), zd = gnm::sampler_latent(104);
    std::vector<float> id;
    for (const auto* z : {&za, &zb, &zc, &zd}) id.insert(id.end(), z->begin(), z->end());
    id.resize(gnm::kIdentityCount);
    gnm::Params p, q, s;
    p.identity = id;
    q.identity = gnm::mirror_identity(id);
    s.identity = gnm::symmetrize_identity(id);
    const auto vp = gnm::evaluate(p), vq = gnm::evaluate(q), vs = gnm::evaluate(s);
    // Compare identity displacements (shape minus the mean head), so GNM's template asymmetry
    // (reported above) does not mask the identity's own.
    const auto disp = [&](const std::vector<Vec3>& v) {
        std::vector<Vec3> d(v.size());
        for (std::size_t i = 0; i < v.size(); ++i) d[i] = v[i] - neutral[i];
        return d;
    };
    const auto dp = disp(vp), dq = disp(vq), ds = disp(vs);
    const std::vector<Vec3> zero(dp.size());
    const double motion = rms(dp, zero), direct = rms(mirrored(dp), dq), none = rms(mirrored(dp), dp), sym = rms(mirrored(ds), ds);
    MESSAGE("template asymmetry " << base * 1e3 << " mm; identity motion " << motion * 1e3 << " mm; mirror error "
                                  << direct * 1e3 << " mm (unmirrored " << none * 1e3 << " mm, reported "
                                  << gnm::mirror_identity_residual(id) * 1e3 << " mm); symmetrized asymmetry " << sym * 1e3 << " mm");
    CHECK(direct < 0.5 * none);
    CHECK(sym < 0.5 * none);
    CHECK(std::abs(direct - gnm::mirror_identity_residual(id)) < 0.25 * direct + 1e-5);
}

TEST_CASE("gnm full: anatomy checks on the neutral head and at the expression extremes") {
    const auto neutral = gnm::evaluate({});
    const gnm::AnatomyReport n = gnm::check_anatomy(neutral);
    MESSAGE("neutral: degenerate " << n.degenerate_triangles << ", flipped " << n.flipped_triangles << ", lid in eye "
                                   << n.lid_in_eye << " (" << n.lid_depth * 1e3 << " mm), lips through teeth " << n.lip_through_teeth
                                   << ", eye radius " << n.eye_radius * 1e3 << " mm");
    CHECK(n.degenerate_triangles == 0);
    CHECK(n.flipped_triangles == 0);
    CHECK(n.lid_depth < 5e-4); // the lids rest on the eyes (0.2 mm on GNM's mean head)
    CHECK(n.lip_through_teeth == 0);
    CHECK(n.eye_radius > 0.012f);
    CHECK(n.eye_radius < 0.016f); // GNM's sclera sphere is 14.5 mm
    // Every single FACS shape at full weight, on the mean and a 2-sigma head. Flipped skin must be
    // exactly GNM's own creases (counted on GNM's NumPy model, tools note in ADR-2630), never new ones.
    const std::vector<std::pair<std::string_view, std::size_t>> upstream_folds = {
        {"brow_lowerer_l", 35}, {"brow_lowerer_r", 35}, {"chin_raiser_b", 7}, {"eyes_closed_l", 13}, {"eyes_closed_r", 11},
        {"jaw_thrust", 2}, {"lip_corner_puller_l", 3}, {"lip_corner_puller_r", 2}, {"lip_funneler_lb", 16},
        {"lip_funneler_lt", 2}, {"lip_funneler_rb", 18}, {"lip_funneler_rt", 4}, {"lip_suck_lb", 1}, {"lip_suck_lt", 9},
        {"lip_suck_rb", 1}, {"lip_suck_rt", 9}, {"lips_toward", 30}, {"mouth_left", 3}, {"mouth_right", 4}};
    std::vector<float> id(gnm::kIdentityCount, 0.0f);
    for (std::size_t i = 0; i < 30; ++i) id[i] = (i % 3 == 0 ? 2.0f : -1.0f);
    for (int which = 0; which < 2; ++which) {
        float worst_lid = 0;
        std::size_t worst_lip = 0, folds = 0;
        std::string worst_lid_name, worst_lip_name;
        for (std::size_t e = 0; e < gnm::kExpressionCount; ++e) {
            gnm::Params p;
            if (which) p.identity = id;
            p.expression.assign(gnm::kExpressionCount, 0.0f);
            p.expression[e] = 1.0f;
            const gnm::AnatomyReport r = gnm::check_anatomy(gnm::evaluate(p), p.identity);
            const std::string_view name = gnm::expression_names()[e];
            CAPTURE(name);
            CHECK(r.degenerate_triangles == 0);
            std::size_t expected = 0;
            for (const auto& [fold, c] : upstream_folds)
                if (fold == name) expected = c;
            if (which == 0) CHECK(r.flipped_triangles == expected);
            else CHECK(r.flipped_triangles < 60); // GNM's creases deepen on extreme heads (measured up to 50)
            folds += r.flipped_triangles;
            if (r.lid_depth > worst_lid) worst_lid = r.lid_depth, worst_lid_name = name;
            if (r.lip_through_teeth > worst_lip) worst_lip = r.lip_through_teeth, worst_lip_name = name;
        }
        const std::string head = which ? "2-sigma head" : "mean head";
        MESSAGE(head << ": folded skin triangles " << folds << ", deepest lid in eye "
                                                       << worst_lid * 1e3 << " mm (" << worst_lid_name << "), most lip vertices behind the incisors "
                                                       << worst_lip << " (" << worst_lip_name << ")");
        CHECK(worst_lid < 1.5e-3); // GNM's eyes_closed reaches about 1 mm
    }
}

TEST_CASE("gnm full: timings (reported, not asserted)") {
    const auto time_ms = [](auto&& f, int n) {
        f();
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < n; ++i) f();
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / n;
    };
    gnm::Params oxr, full;
    oxr.identity.assign(gnm::kOpenXrIdentityCount, 0.5f);
    full.identity.assign(gnm::kIdentityCount, 0.5f);
    full.expression.assign(gnm::kExpressionCount, 0.2f);
    oxr.expression = full.expression;
    const double e126 = time_ms([&] { (void)gnm::evaluate(oxr); }, 20), e253 = time_ms([&] { (void)gnm::evaluate(full); }, 20);
    const double g253 = time_ms([&] { (void)gnm::generate(full); }, 5);
    const double dec = time_ms([&] { (void)gnm::sample_identity({}, 5); }, 50);
    const std::vector<float> labels(gnm::kSamplerExpressionLabels, 0.05f);
    const double sex = time_ms([&] { (void)gnm::sample_expression(labels, 5); }, 50);
    const auto v = gnm::evaluate(full);
    const double chk = time_ms([&] { (void)gnm::check_anatomy(v, full.identity); }, 5);
    MESSAGE("evaluate: 126 identity " << e126 << " ms, 253 identity " << e253 << " ms; generate (253) " << g253
                                      << " ms; sample_identity " << dec << " ms; sample_expression (decode + PCA->FACS) " << sex
                                      << " ms; check_anatomy " << chk << " ms");
}
