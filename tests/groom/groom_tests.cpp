// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC Groom (ADR-0367): guides, render strands, LOD, regions and .vgroom.
#include "gamut/groom/groom.hpp"
#include "../timing_budget.hpp"

#include <doctest.h>

#include <bit>
#include <chrono>
#include <cmath>
#include <ostream>

using namespace gamut;
using namespace gamut::groom;
using math::Quat;
using math::Vec3;
using math::Vec4;

namespace {

constexpr float kPi = 3.14159265358979f;

// A UV sphere "head" of radius `r`; mask(p) gives the per-vertex mask.
template <typename Mask> Surface sphere(float r, Mask&& mask, int rings = 40, int sectors = 64) {
    Surface s;
    for (int i = 0; i <= rings; ++i) {
        const float th = kPi * static_cast<float>(i) / static_cast<float>(rings);
        for (int j = 0; j <= sectors; ++j) {
            const float ph = 2 * kPi * static_cast<float>(j) / static_cast<float>(sectors);
            const Vec3 n{std::sin(th) * std::cos(ph), std::cos(th), std::sin(th) * std::sin(ph)};
            s.positions.push_back(n * r);
            s.normals.push_back(n);
            s.mask.push_back(mask(n * r));
        }
    }
    for (int i = 0; i < rings; ++i)
        for (int j = 0; j < sectors; ++j) {
            const auto a = static_cast<std::uint32_t>(i * (sectors + 1) + j), b = a + static_cast<std::uint32_t>(sectors + 1);
            s.indices.insert(s.indices.end(), {a, b, a + 1, a + 1, b, b + 1});
        }
    return s;
}

Surface scalp() {
    return sphere(0.1f, [](Vec3 p) { return p.y > 0.02f ? 1.0f : 0.0f; });
}

float max_diff(const StrandBuffer& a, const StrandBuffer& b) {
    float d = 0;
    for (std::size_t i = 0; i < a.points.size() && i < b.points.size(); ++i)
        d = std::max({d, std::abs(a.points[i].x - b.points[i].x), std::abs(a.points[i].y - b.points[i].y),
                      std::abs(a.points[i].z - b.points[i].z)});
    return d;
}

} // namespace

TEST_CASE("groom: sphere fit recovers a head") {
    const Surface s = sphere(0.11f, [](Vec3) { return 1.0f; });
    std::vector<Vec3> pts = s.positions;
    for (Vec3& p : pts) p = p + Vec3{0.2f, 1.6f, -0.05f};
    const Sphere f = fit_sphere(pts);
    CHECK(f.radius == doctest::Approx(0.11f).epsilon(0.01));
    CHECK(f.centre.y == doctest::Approx(1.6f).epsilon(0.001));
    CHECK(f.centre.x == doctest::Approx(0.2f).epsilon(0.001));
}

TEST_CASE("groom: scalp guides cover the masked cap, keep their spacing and stay outside the head") {
    const Surface s = scalp();
    auto layer = grow_layer(s, Region::Scalp, region_style(Region::Scalp), 7);
    REQUIRE(layer.ok());
    const Layer& l = *layer;
    CHECK(l.name == "scalp");
    // Cap area above y = 0.02 on r = 0.1: 2 pi r h = 2 pi * 0.1 * 0.08 = 0.0503 m^2 = 503 cm^2.
    CHECK(l.guides.size() > 150);
    for (std::size_t i = 0; i < l.guides.size(); ++i) {
        const Guide& g = l.guides[i];
        REQUIRE(g.points.size() == l.style.segments + 1);
        CHECK(g.root.y > 0.0f);
        const float seg = l.style.length / static_cast<float>(l.style.segments);
        for (std::size_t k = 1; k < g.points.size(); ++k) {
            CHECK(math::length(g.points[k] - g.points[k - 1]) == doctest::Approx(seg).epsilon(0.01));
            CHECK(math::length(g.points[k]) > 0.0995f); // outside the head
        }
        for (std::size_t j = i + 1; j < l.guides.size(); ++j)
            REQUIRE(math::length(g.root - l.guides[j].root) >= l.style.guide_spacing * 0.999f);
    }
    // Render strands: density 40/cm^2 over ~500 cm^2 (the mesh cap is slightly smaller).
    CHECK(l.strands.size() > 17000);
    CHECK(l.strands.size() < 21000);
    for (const Strand& st : l.strands) {
        CHECK(st.weights[0] + st.weights[1] + st.weights[2] == doctest::Approx(1.0f));
        CHECK(st.weights[0] >= st.weights[1]);
    }
}

TEST_CASE("groom: render strands start on the surface and follow their guides") {
    const Surface s = scalp();
    auto layer = grow_layer(s, Region::Scalp, region_style(Region::Scalp), 3);
    REQUIRE(layer.ok());
    const auto rest = guide_points(*layer);
    StrandBuffer out;
    deform_strands(*layer, rest, {}, out);
    REQUIRE(out.strands == layer->strands.size());
    REQUIRE(out.points_per_strand == layer->style.segments + 1);
    REQUIRE(out.colors.size() == out.strands);
    float worst_root = 0, max_len = 0;
    for (std::uint32_t i = 0; i < out.strands; ++i) {
        const auto* p = &out.points[i * out.points_per_strand];
        const Vec3 root{p[0].x, p[0].y, p[0].z};
        worst_root = std::max(worst_root, std::abs(math::length(root) - 0.1f));
        CHECK(p[0].w > p[out.points_per_strand - 1].w); // tapered
        float len = 0;
        for (std::uint32_t k = 1; k < out.points_per_strand; ++k)
            len += math::length(Vec3{p[k].x, p[k].y, p[k].z} - Vec3{p[k - 1].x, p[k - 1].y, p[k - 1].z});
        max_len = std::max(max_len, len);
        REQUIRE(std::isfinite(len));
    }
    CHECK(worst_root < 0.0005f);              // roots on the (faceted) sphere
    CHECK(max_len < layer->style.length * 1.6f); // frizz and clumping do not explode the length
}

TEST_CASE("groom: moving the guides rigidly moves the strands rigidly") {
    const Surface s = scalp();
    auto layer = grow_layer(s, Region::Scalp, region_style(Region::Scalp), 11);
    REQUIRE(layer.ok());
    auto g = guide_points(*layer);
    StrandBuffer a, b;
    const Lod lod{0.2f, 0};
    deform_strands(*layer, g, lod, a);
    const Quat q = math::normalize(Quat::axis_angle({0.3f, 1, 0.2f}, 0.9f));
    const Vec3 t{0.4f, 1.7f, -0.2f};
    for (Vec3& p : g) p = q.rotate(p) + t;
    deform_strands(*layer, g, lod, b);
    for (Vec4& p : a.points) {
        const Vec3 r = q.rotate(Vec3{p.x, p.y, p.z}) + t;
        p = {r.x, r.y, r.z, p.w};
    }
    CHECK(max_diff(a, b) < 2e-4f); // float rounding at 1.7 m from the origin, well under a strand width
}

TEST_CASE("groom: LOD keeps an even prefix of wider strands and fewer segments") {
    const Surface s = scalp();
    auto layer = grow_layer(s, Region::Scalp, region_style(Region::Scalp), 5);
    REQUIRE(layer.ok());
    const auto g = guide_points(*layer);
    StrandBuffer full, quarter, coarse;
    deform_strands(*layer, g, {}, full);
    deform_strands(*layer, g, {0.25f, 0}, quarter);
    deform_strands(*layer, g, {1.0f, 4}, coarse);
    CHECK(quarter.strands == static_cast<std::uint32_t>(std::ceil(full.strands * 0.25f)));
    for (std::uint32_t i = 0; i < quarter.strands; i += 97) {
        const auto& f = full.points[i * full.points_per_strand];
        const auto& h = quarter.points[i * quarter.points_per_strand];
        CHECK(h.x == doctest::Approx(f.x));
        // 1 / sqrt(kept): a quarter, less half the 10 % fade band (ADR-0998), whose strands thin out.
        const float wide = f.w / std::sqrt(0.25f * 0.95f);
        if (i < quarter.strands * 9 / 10) CHECK(h.w == doctest::Approx(wide));
        else CHECK(h.w <= wide * 1.0001f);
    }
    CHECK(coarse.points_per_strand == 5u);
    // The prefix is spread over the whole cap: its centroid matches the full groom's.
    Vec3 cf{}, cq{};
    for (std::uint32_t i = 0; i < full.strands; ++i) cf = cf + Vec3{full.points[i * full.points_per_strand].x, full.points[i * full.points_per_strand].y, full.points[i * full.points_per_strand].z};
    for (std::uint32_t i = 0; i < quarter.strands; ++i) cq = cq + Vec3{quarter.points[i * quarter.points_per_strand].x, quarter.points[i * quarter.points_per_strand].y, quarter.points[i * quarter.points_per_strand].z};
    cf = cf * (1.0f / static_cast<float>(full.strands));
    cq = cq * (1.0f / static_cast<float>(quarter.strands));
    CHECK(math::length(cf - cq) < 0.004f);
}

TEST_CASE("groom: growth is deterministic per seed") {
    const Surface s = scalp();
    auto a = grow_layer(s, Region::Scalp, region_style(Region::Scalp), 9);
    auto b = grow_layer(s, Region::Scalp, region_style(Region::Scalp), 9);
    auto c = grow_layer(s, Region::Scalp, region_style(Region::Scalp), 10);
    REQUIRE((a.ok() && b.ok() && c.ok()));
    REQUIRE(a->guides.size() == b->guides.size());
    CHECK(a->guides[5].points[3].x == b->guides[5].points[3].x);
    CHECK(a->strands[100].seed == b->strands[100].seed);
    CHECK(a->strands[100].seed != c->strands[100].seed);
}

TEST_CASE("groom: every region grows from the same system with its own shape") {
    // Brows: a band above the eyes on the front (+z) of the head.
    const Surface brows = sphere(0.1f, [](Vec3 p) { return p.z > 0.06f && p.y > 0.025f && p.y < 0.04f && std::abs(p.x) > 0.01f ? 1.0f : 0.0f; });
    auto b = grow_layer(brows, Region::Eyebrows, region_style(Region::Eyebrows), 2);
    REQUIRE(b.ok());
    CHECK(b->strands.size() > 50);
    for (const Guide& g : b->guides) { // combed outward, away from the nose
        const float dx = g.points.back().x - g.root.x;
        CHECK((g.root.x > 0 ? dx > 0 : dx < 0));
    }
    // Lashes: a thin lid line; they curl up.
    const Surface lids = sphere(0.1f, [](Vec3 p) { return p.z > 0.08f && p.y > 0.005f && p.y < 0.01f ? 1.0f : 0.0f; });
    auto l = grow_layer(lids, Region::Eyelashes, region_style(Region::Eyelashes), 2);
    REQUIRE(l.ok());
    for (const Guide& g : l->guides) CHECK(g.points.back().y > g.points[1].y);
    // Beard on the lower face, moustache, sideburns, body: all grow and point down.
    const Surface jaw = sphere(0.1f, [](Vec3 p) { return p.y < -0.03f && p.z > 0.0f ? 1.0f : 0.0f; });
    for (const Region r : {Region::Beard, Region::Moustache, Region::Sideburns, Region::Body}) {
        auto x = grow_layer(jaw, r, region_style(r), 4);
        REQUIRE(x.ok());
        CHECK(!x->strands.empty());
        CHECK(x->strands.size() <= region_style(r).max_strands);
        float down = 0;
        for (const Guide& g : x->guides) down += g.points.back().y - g.points[1].y;
        CHECK(down < 0);
    }
    // Region names round trip, with synonyms.
    for (const Region r : {Region::Scalp, Region::Eyebrows, Region::Eyelashes, Region::Moustache, Region::Beard,
                           Region::Sideburns, Region::Body, Region::Custom})
        CHECK(parse_region(region_name(r)) == r);
    CHECK(parse_region("lashes") == Region::Eyelashes);
    CHECK_FALSE(parse_region("feathers").has_value());
}

TEST_CASE("groom: curls wind around the strand") {
    const Surface s = scalp();
    Style st = region_style(Region::Scalp);
    st.curl_radius = 0.004f;
    st.curl_frequency = 60.0f;
    st.frizz = 0;
    st.clump = 0;
    st.segments = 24;
    auto curly = grow_layer(s, Region::Scalp, st, 1);
    st.curl_radius = 0;
    auto straight = grow_layer(s, Region::Scalp, st, 1);
    REQUIRE((curly.ok() && straight.ok()));
    StrandBuffer a, b;
    deform_strands(*curly, guide_points(*curly), {0.05f, 0}, a);
    deform_strands(*straight, guide_points(*straight), {0.05f, 0}, b);
    const float d = max_diff(a, b);
    CHECK(d > 0.003f);
    CHECK(d < 0.0045f);
}

TEST_CASE("groom: .vgroom round trips and cooks identical strands") {
    const Surface s = scalp();
    Groom g;
    g.name = "Crop";
    auto hair = grow_layer(s, Region::Scalp, region_style(Region::Scalp), 21);
    REQUIRE(hair.ok());
    g.layers.push_back(*hair);
    const std::string text = json::stringify(to_json(g));
    auto doc = json::parse(text);
    REQUIRE(doc.ok());
    auto back = from_json(*doc);
    REQUIRE(back.ok());
    REQUIRE(back->layers.size() == 1);
    Layer& l = back->layers[0];
    CHECK(l.name == "scalp");
    CHECK(l.region == Region::Scalp);
    CHECK(l.style == hair->style);
    REQUIRE(l.guides.size() == hair->guides.size());
    REQUIRE(build_strands(l, s).ok());
    REQUIRE(l.strands.size() == hair->strands.size());
    StrandBuffer a, b;
    deform_strands(*hair, guide_points(*hair), {0.1f, 0}, a);
    deform_strands(l, guide_points(l), {0.1f, 0}, b);
    CHECK(max_diff(a, b) < 1e-5f);
    const GroomStats st = stats(*back);
    CHECK(st.layers == 1u);
    CHECK(st.strands == l.strands.size());
}

TEST_CASE("groom: invalid input is reported") {
    const Surface s = scalp();
    Style st = region_style(Region::Scalp);
    st.segments = 0;
    CHECK_FALSE(grow_layer(s, Region::Scalp, st, 1).ok());
    CHECK_FALSE(grow_layer(Surface{}, Region::Scalp, region_style(Region::Scalp), 1).ok());
    const Surface bald = sphere(0.1f, [](Vec3) { return 0.0f; });
    CHECK_FALSE(grow_layer(bald, Region::Scalp, region_style(Region::Scalp), 1).ok());
    auto hair = grow_layer(s, Region::Scalp, region_style(Region::Scalp), 1);
    REQUIRE(hair.ok());
    Groom g;
    g.layers.push_back(*hair);
    g.layers[0].guides[0].points.pop_back();
    auto v = validate(g);
    REQUIRE_FALSE(v.ok());
    CHECK(v.error().message.find("guide 0") != std::string::npos);
    g.layers[0] = *hair;
    g.layers[0].guides[2].points[1].x = NAN;
    CHECK_FALSE(validate(g).ok());
    CHECK_FALSE(from_json(json::parse("{\"format\":\"gamut.groom\",\"version\":2,\"layers\":[]}").value()).ok());
    CHECK_FALSE(from_json(json::parse("{\"format\":\"gamut.groom\",\"version\":1,\"layers\":[{\"name\":\"x\",\"region\":\"fur\"}]}").value()).ok());
}

TEST_CASE("groom: deforming a full scalp stays within a frame budget") {
    const Surface s = scalp();
    Style st = region_style(Region::Scalp);
    auto hair = grow_layer(s, Region::Scalp, st, 1);
    REQUIRE(hair.ok());
    const auto g = guide_points(*hair);
    StrandBuffer out;
    const auto t0 = std::chrono::steady_clock::now();
    deform_strands(*hair, g, {}, out);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("deform " << out.strands << " strands x " << out.points_per_strand << " points: " << ms << " ms");
    CHECK(out.strands > 17000);
    GAMUT_CHECK_BUDGET(ms, 2000.0); // the shader path replaces this on GPU
}

TEST_CASE("groom: GPU deform inputs mirror deform_strands (ADR-0982)") {
    Style st = region_style(Region::Scalp);
    st.curl_radius = 0.003f;
    st.curl_frequency = 20.0f;
    auto layer = grow_layer(scalp(), Region::Scalp, st, 5);
    REQUIRE(layer.ok());
    std::vector<Vec4> rec;
    pack_gpu_strands(*layer, rec);
    REQUIRE(rec.size() == layer->strands.size() * kGpuStrandRecordVec4s);
    const Strand& s = layer->strands[7];
    const Vec4* r = rec.data() + 7 * kGpuStrandRecordVec4s;
    CHECK(std::bit_cast<std::uint32_t>(r[0].x) == s.guides[0]);
    CHECK(std::bit_cast<std::uint32_t>(r[0].w) == s.clump);
    CHECK(r[1].x == s.weights[0]);
    CHECK(r[1].x + r[1].y + s.weights[2] == doctest::Approx(1.0f));
    CHECK(r[1].z == s.length);
    CHECK(r[1].w == s.phase);
    CHECK(r[2].x == s.offset.x);
    CHECK(r[2].w == s.width);
    CHECK(r[3].y == layer->style.root_color.y * s.color.y);
    CHECK(std::bit_cast<std::uint32_t>(r[3].w) == s.seed);
    const auto g = guide_points(*layer);
    for (const Lod lod : {Lod{}, Lod{0.25f, 4}, Lod{0.0f, 0}}) {
        StrandBuffer out;
        deform_strands(*layer, g, lod, out);
        const GpuDeformParams p = gpu_deform_params(*layer, lod);
        CHECK(p.strands == out.strands);
        if (out.strands) CHECK(p.points == out.points_per_strand);
        if (out.strands) CHECK(p.per_guide == layer->style.segments + 1);
    }
    const GpuDeformParams p = gpu_deform_params(*layer, {});
    CHECK(p.style1.w == 1.0f); // curl on
    CHECK(p.style1.y == doctest::Approx(st.root_width));
    CHECK(p.style2.y == 0.0f); // full detail: no LOD fade
}

TEST_CASE("groom: partial LODs thin the last kept strands instead of popping them (ADR-0998)") {
    auto layer = grow_layer(scalp(), Region::Scalp, region_style(Region::Scalp), 5);
    REQUIRE(layer.ok());
    const auto g = guide_points(*layer);
    const auto n = layer->strands.size();
    // Root width of strand i at a given keep, relative to its authored width.
    const auto width = [&](float keep, std::size_t i) {
        StrandBuffer out;
        deform_strands(*layer, g, Lod{keep, 0}, out);
        return i < out.strands ? out.points[i * out.points_per_strand].w / layer->strands[i].width : 0.0f;
    };
    // Full detail is unchanged: every strand at its width.
    for (std::size_t i : {std::size_t{0}, n / 2, n - 1}) CHECK(width(1.0f, i) == doctest::Approx(layer->style.root_width));
    // At half detail the first strands are widened, the last kept one is nearly gone.
    StrandBuffer half;
    deform_strands(*layer, g, Lod{0.5f, 0}, half);
    const float front = width(0.5f, 0), last = width(0.5f, half.strands - 1);
    MESSAGE("half LOD: first strand x" << front / layer->style.root_width << ", last kept x" << last / layer->style.root_width);
    CHECK(front > layer->style.root_width * 1.4f);
    CHECK(last < front * 0.05f);
    // A strand near the end of the prefix fades continuously as the LOD shrinks past it.
    const std::size_t probe = half.strands - half.strands / 40;
    float prev = width(0.5f + 0.02f, probe);
    for (float keep = 0.5f + 0.015f; keep > 0.48f; keep -= 0.005f) {
        const float w = width(keep, probe);
        CHECK(w <= prev * 1.02f);
        CHECK(prev - w < front * 0.3f); // no jump to 0
        prev = w;
    }
    CHECK(prev == 0.0f);
    // The GPU parameters describe the same fade.
    const GpuDeformParams p = gpu_deform_params(*layer, Lod{0.5f, 0});
    CHECK(p.style2.x == doctest::Approx(static_cast<float>(n) * 0.5f));
    CHECK(p.style2.y > 0.0f);
    CHECK(p.style1.y == doctest::Approx(front));
}

TEST_CASE("groom: baked strand occlusion darkens inner hair, not the outer layer (ADR-2624)") {
    Style st = region_style(Region::Scalp);
    auto layer = grow_layer(scalp(), Region::Scalp, st, 3);
    REQUIRE(layer.ok());
    const auto t0 = std::chrono::steady_clock::now();
    bake_strand_occlusion(*layer);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    MESSAGE("occlusion bake " << layer->strands.size() << " strands: " << ms << " ms");
    double root = 0, mid = 0, tip = 0;
    float lo = 1, hi = 0;
    for (const Strand& s : layer->strands) {
        for (float v : s.occlusion) {
            CHECK(v >= 0.0f);
            CHECK(v <= 1.0f);
            lo = std::min(lo, v), hi = std::max(hi, v);
        }
        root += s.occlusion[0], mid += s.occlusion[1], tip += s.occlusion[2];
    }
    const double n = static_cast<double>(layer->strands.size());
    root /= n, mid /= n, tip /= n;
    MESSAGE("mean occlusion root " << root << " mid " << mid << " tip " << tip);
    CHECK(root < tip); // roots sit in the thickest hair against the head
    CHECK(root < 0.7);
    CHECK(tip > 0.4);
    CHECK(hi - lo > 0.3f); // varies across the groom
    // Deterministic and the cook calls it.
    auto again = grow_layer(scalp(), Region::Scalp, st, 3);
    REQUIRE(again.ok());
    bool same = true;
    for (std::size_t i = 0; i < 64; ++i) same = same && again->strands[i].occlusion == layer->strands[i].occlusion;
    CHECK(same);
    // Packed: 6 bits each, into the appearance record with the tip colour.
    const Strand& s = layer->strands[11];
    const Vec4 a = strand_appearance(*layer, s);
    CHECK(a.x == layer->style.tip_color.x * s.color.x);
    const auto bits = static_cast<std::uint32_t>(a.w);
    CHECK(static_cast<float>(bits) == a.w);
    CHECK((bits >> 6) == pack_strand_occlusion(s));
    CHECK(static_cast<float>(bits >> 18) / 63.0f == doctest::Approx(s.occlusion[0]).epsilon(0.02));
    std::vector<Vec4> rec;
    pack_gpu_strands(*layer, rec);
    CHECK(rec[11 * kGpuStrandRecordVec4s + 5].w == a.w);
    StrandBuffer out;
    deform_strands(*layer, guide_points(*layer), {}, out);
    REQUIRE(out.appearance.size() == out.strands);
    CHECK(out.appearance[11].w == a.w);
    // Other regions keep open sky.
    auto brows = grow_layer(scalp(), Region::Eyebrows, region_style(Region::Eyebrows), 3);
    if (brows.ok() && !brows->strands.empty()) CHECK(brows->strands[0].occlusion[0] == 1.0f);
}

// ADR-2626: long hair grown on a sphere head falls along it instead of standing off it like a wig,
// keeps its segment lengths and stays outside the head; short hair is unchanged.
TEST_CASE("groom: drape lays long hair along the head sphere and leaves short hair alone (ADR-2626)") {
    const Surface s = scalp();
    const auto standoff = [&](float len, float drape, float* min_gap) {
        Style st = region_style(Region::Scalp);
        st.length = len, st.drape = drape;
        auto layer = grow_layer(s, Region::Scalp, st, 7);
        REQUIRE(layer.ok());
        const Sphere head = fit_sphere(std::span<const Vec3>(s.positions));
        double sum = 0;
        std::size_t n = 0;
        float gap = 1e9f;
        for (const Guide& g : layer->guides) {
            const float seg = len / static_cast<float>(st.segments);
            for (std::size_t k = 1; k < g.points.size(); ++k) {
                CHECK(length(g.points[k] - g.points[k - 1]) == doctest::Approx(seg).epsilon(1e-3));
                const float h = length(g.points[k] - head.centre) - head.radius;
                gap = std::min(gap, h);
                sum += h, ++n;
            }
        }
        if (min_gap) *min_gap = gap;
        return sum / double(n);
    };
    float gap = 0;
    const double wig = standoff(0.2f, 0.0f, nullptr), draped = standoff(0.2f, 1.0f, &gap);
    MESSAGE("20 cm hair: mean height over the head " << wig * 1000 << " mm, draped " << draped * 1000 << " mm");
    CHECK(draped < wig * 0.6);
    CHECK(gap > 0.0f);
    CHECK(standoff(0.07f, 1.0f, nullptr) == doctest::Approx(standoff(0.07f, 0.0f, nullptr)));
}

// ADR-2627: frizz is spread over the strands as hair is, mostly smooth with a few flyaways, rather
// than every strand equally fuzzy.
TEST_CASE("groom: frizz leaves most strands smooth and sends a few flying (ADR-2627)") {
    const Surface s = scalp();
    Style st = region_style(Region::Scalp);
    st.frizz = 0.08f;
    auto layer = grow_layer(s, Region::Scalp, st, 21);
    REQUIRE(layer.ok());
    Layer calm = *layer;
    calm.style.frizz = 0;
    const std::vector<Vec3> g = guide_points(*layer);
    StrandBuffer a, b;
    deform_strands(*layer, g, Lod{}, a);
    deform_strands(calm, g, Lod{}, b);
    REQUIRE(a.points.size() == b.points.size());
    std::vector<float> dev;
    for (std::uint32_t i = 0; i < a.strands; ++i) {
        float m = 0;
        for (std::uint32_t k = 0; k < a.points_per_strand; ++k) {
            const Vec4 p = a.points[i * a.points_per_strand + k], q = b.points[i * b.points_per_strand + k];
            m = std::max(m, length(Vec3{p.x - q.x, p.y - q.y, p.z - q.z}));
        }
        dev.push_back(m);
    }
    std::sort(dev.begin(), dev.end());
    const float median = dev[dev.size() / 2], p98 = dev[dev.size() * 98 / 100];
    const std::size_t wild = std::count_if(dev.begin(), dev.end(), [&](float d) { return d > median * 3.0f; });
    MESSAGE("frizz deviation: median " << median * 1000 << " mm, 98th percentile " << p98 * 1000 << " mm, "
                                        << wild << " of " << dev.size() << " strands over 3x the median");
    CHECK(p98 > median * 4.0f);
    CHECK(wild > dev.size() / 50);
    CHECK(wild < dev.size() / 8);
}
