// SPDX-License-Identifier: Apache-2.0
// Hair cards from a strand groom (ADR-1133) and the runtime clump tier (ADR-1924).
#include "gamut/groom/cards.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/groom/groom.hpp"

#include <doctest.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <ostream>

using namespace gamut;
using namespace gamut::groom;
using math::Quat;
using math::Vec3;

namespace {

Layer scalp_layer(float curl = 0.0f) {
    const Surface head = make_head_surface(0.1f);
    Style st = region_style(Region::Scalp);
    st.length = 0.18f;
    st.segments = 16;
    st.clump = 0.5f;
    if (curl > 0) st.curl_radius = curl, st.curl_frequency = 40.0f;
    auto layer = grow_layer(head, Region::Scalp, st, 7, "scalp");
    REQUIRE(layer);
    return std::move(layer.value());
}

float curve_distance(const std::vector<Vec3>& pts, Vec3 p) {
    float best = 1e30f;
    for (std::size_t k = 0; k + 1 < pts.size(); ++k) {
        const Vec3 a = pts[k], ab = pts[k + 1] - a;
        const float t = std::clamp(math::dot(p - a, ab) / std::max(math::dot(ab, ab), 1e-20f), 0.0f, 1.0f);
        best = std::min(best, math::length(p - (a + ab * t)));
    }
    return best;
}

} // namespace

TEST_CASE("groom cards: one card per clump, sized from its strands (ADR-1133)") {
    const Layer layer = scalp_layer();
    const auto t0 = std::chrono::steady_clock::now();
    auto made = make_cards(layer);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    REQUIRE(made);
    const CardMesh& m = made->mesh;
    MESSAGE(layer.guides.size() << " guides, " << layer.strands.size() << " strands -> " << m.cards() << " cards, "
                                << m.positions.size() << " vertices, " << m.indices.size() / 3 << " triangles in " << ms << " ms");
    CHECK(m.cards() > 50);
    CHECK(m.cards() <= layer.guides.size());
    CHECK(m.strands_covered >= layer.strands.size() * 8 / 10);
    CHECK(m.vertices_per_card == 17 * 3);
    CHECK(m.positions.size() == m.cards() * 17 * 3);
    CHECK(m.indices.size() == m.cards() * 16 * 2 * 6);
    for (const std::uint32_t i : m.indices) REQUIRE(i < m.positions.size());
    float wmin = 1e9f, wmax = 0, wsum = 0;
    for (const float w : m.card_width) wmin = std::min(wmin, w), wmax = std::max(wmax, w), wsum += w;
    MESSAGE("card width " << wmin * 1000 << " .. " << wmax * 1000 << " mm, mean " << wsum / float(m.cards()) * 1000 << " mm");
    CHECK(wmin >= 0.002f - 1e-6f);
    CHECK(wmax <= 0.04f + 1e-6f);
    // Triangles face their normals (counter-clockwise), and normals point away from the head.
    int facing = 0, outward = 0;
    for (std::size_t t = 0; t < m.indices.size(); t += 3) {
        const Vec3 a = m.positions[m.indices[t]], b = m.positions[m.indices[t + 1]], c = m.positions[m.indices[t + 2]];
        const Vec3 n = math::cross(b - a, c - a);
        facing += math::dot(n, m.normals[m.indices[t]]) > 0 ? 1 : 0;
    }
    for (std::size_t v = 0; v < m.positions.size(); v += m.vertices_per_card) outward += math::dot(m.normals[v], m.positions[v]) > 0 ? 1 : 0;
    CHECK(facing == int(m.indices.size() / 3));
    CHECK(outward >= int(m.cards()) * 95 / 100);
    // The strands a card replaces lie on it: most rest strand points are within the card's half
    // width of its centre curve.
    StrandBuffer rest;
    deform_strands(layer, guide_points(layer), Lod{}, rest);
    std::size_t in = 0, total = 0;
    for (std::size_t c = 0; c < m.cards(); ++c) {
        std::vector<Vec3> centre;
        for (std::size_t k = 0; k < 17; ++k) centre.push_back(layer.guides[m.card_guide[c]].points[k]);
        for (std::uint32_t s = 0; s < rest.strands; ++s) {
            if (layer.strands[s].clump != m.card_guide[c]) continue;
            for (std::uint32_t j = 0; j < rest.points_per_strand; j += 3) {
                total++;
                in += curve_distance(centre, rest.points[std::size_t(s) * rest.points_per_strand + j].xyz()) <= 0.5f * m.card_width[c] + 0.002f;
            }
        }
    }
    MESSAGE("strand points on their card: " << 100.0 * double(in) / double(total) << " %");
    CHECK(double(in) / double(total) > 0.85);
}

TEST_CASE("groom cards: rest, rigid head turns and simulated guides re-pose the cards (ADR-1133)") {
    const Layer layer = scalp_layer();
    auto made = make_cards(layer);
    REQUIRE(made);
    const CardMesh& m = made->mesh;
    const std::vector<Vec3> guides = guide_points(layer);
    std::vector<Vec3> p, n;
    deform_cards(layer, m, guides, Quat{}, p, n);
    float d = 0;
    for (std::size_t v = 0; v < p.size(); ++v) d = std::max(d, math::length(p[v] - m.positions[v]));
    CHECK(d < 1e-6f);
    // A rigid head turn moves the cards rigidly.
    const Quat q = math::normalize(Quat::axis_angle(math::normalize(Vec3{0.3f, 1, 0.2f}), 0.9f));
    std::vector<Vec3> turned = guides;
    for (Vec3& g : turned) g = q.rotate(g);
    deform_cards(layer, m, turned, q, p, n);
    d = 0;
    float dn = 0;
    for (std::size_t v = 0; v < p.size(); ++v) {
        d = std::max(d, math::length(p[v] - q.rotate(m.positions[v])));
        dn = std::max(dn, math::length(n[v] - q.rotate(m.normals[v])));
    }
    MESSAGE("rigid turn: position error " << d * 1e6f << " um, normal error " << dn);
    CHECK(d < 2e-5f);
    CHECK(dn < 1e-3f);
    // Guides swung by the simulation: the card centre stays on its guide.
    std::vector<Vec3> swung = guides;
    std::size_t at = 0;
    for (const Guide& g : layer.guides) {
        for (std::size_t k = 0; k < g.points.size(); ++k) {
            const float s = float(k) / float(g.points.size() - 1);
            swung[at + k] = swung[at + k] + Vec3{0.04f * s * s, -0.01f * s, 0.03f * s};
        }
        at += g.points.size();
    }
    deform_cards(layer, m, swung, Quat{}, p, n);
    float off = 0;
    std::vector<std::size_t> first(layer.guides.size() + 1, 0);
    for (std::size_t g = 0; g < layer.guides.size(); ++g) first[g + 1] = first[g] + layer.guides[g].points.size();
    for (std::size_t v = 1; v < p.size(); v += 3) {
        const std::uint32_t g = m.guide[v];
        const std::vector<Vec3> curve(swung.begin() + std::ptrdiff_t(first[g]), swung.begin() + std::ptrdiff_t(first[g + 1]));
        off = std::max(off, curve_distance(curve, p[v]) - m.offset[v].z);
    }
    CHECK(off < 1e-4f);
}

TEST_CASE("groom cards: the atlas is baked from the strands in card space (ADR-1133)") {
    const Layer layer = scalp_layer(0.004f);
    CardOptions o;
    o.atlas_size = 512;
    o.atlas_tiles = 4;
    auto made = make_cards(layer, o);
    REQUIRE(made);
    const CardAtlas& a = made->atlas;
    CHECK(a.size == 512);
    CHECK(a.rgba.size() == 512u * 512u * 4u);
    const std::uint32_t tp = a.size / a.tiles;
    int used = 0;
    for (std::uint32_t tile = 0; tile < a.tiles * a.tiles; ++tile) {
        const bool referenced = std::find(made->mesh.card_tile.begin(), made->mesh.card_tile.end(), tile) != made->mesh.card_tile.end();
        if (!referenced) continue;
        ++used;
        const std::uint32_t x0 = tile % a.tiles * tp, y0 = tile / a.tiles * tp;
        double cov = 0, mid = 0, edge = 0, root_b = 0, tip_b = 0;
        int nroot = 0, ntip = 0;
        for (std::uint32_t y = 0; y < tp; ++y)
            for (std::uint32_t x = 0; x < tp; ++x) {
                const auto px = a.at(x0 + x, y0 + y);
                cov += px[0];
                if (x > tp * 2 / 5 && x < tp * 3 / 5) mid += px[0];
                if (x < tp / 10 || x > tp * 9 / 10) edge += px[0];
                if (px[0] > 128 && y < tp / 5) root_b += px[2], ++nroot;
                if (px[0] > 128 && y > tp * 3 / 5) tip_b += px[2], ++ntip;
            }
        cov /= 255.0 * tp * tp;
        mid /= 255.0 * tp * (tp / 5);
        edge /= 255.0 * tp * (tp / 5);
        if (used == 1) MESSAGE("tile " << tile << ": coverage " << cov << ", centre " << mid << ", edges " << edge);
        CHECK(cov > 0.1);
        CHECK(cov < 0.95);
        CHECK(mid > edge);
        REQUIRE(nroot > 0);
        REQUIRE(ntip > 0);
        CHECK(root_b / nroot < tip_b / ntip);
    }
    CHECK(used > 4);
    // Every vertex's UV stays inside its card's tile.
    const CardMesh& m = made->mesh;
    for (std::size_t c = 0; c < m.cards(); ++c) {
        const std::uint32_t tile = m.card_tile[c];
        const float u0 = float(tile % a.tiles) / float(a.tiles), v0 = float(tile / a.tiles) / float(a.tiles);
        for (std::size_t k = 0; k < m.vertices_per_card; ++k) {
            const auto uv = m.uvs[c * m.vertices_per_card + k];
            CHECK(uv[0] >= u0);
            CHECK(uv[0] <= u0 + 1.0f / float(a.tiles));
            CHECK(uv[1] >= v0);
            CHECK(uv[1] <= v0 + 1.0f / float(a.tiles));
        }
    }
}

TEST_CASE("groom cards: clump-strand tier, one wide strand per card (ADR-1133)") {
    const Layer layer = scalp_layer(0.004f);
    auto made = make_cards(layer);
    REQUIRE(made);
    const Layer cl = clump_strand_layer(layer, made->mesh);
    CHECK(cl.strands.size() == made->mesh.cards());
    Groom g;
    g.layers.push_back(cl);
    CHECK(validate(g));
    StrandBuffer out;
    deform_strands(cl, guide_points(cl), Lod{}, out);
    REQUIRE(out.strands == cl.strands.size());
    float off = 0, wratio_min = 1e9f, wratio_max = 0;
    for (std::uint32_t s = 0; s < out.strands; ++s) {
        const Guide& gd = cl.guides[cl.strands[s].guides[0]];
        float wsum = 0;
        for (std::uint32_t j = 0; j < out.points_per_strand; ++j) {
            const auto p = out.points[std::size_t(s) * out.points_per_strand + j];
            off = std::max(off, curve_distance(gd.points, p.xyz()));
            wsum += p.w;
        }
        const float r = wsum / float(out.points_per_strand) / made->mesh.card_mean_width[s];
        wratio_min = std::min(wratio_min, r), wratio_max = std::max(wratio_max, r);
    }
    MESSAGE("clump strands: off-guide " << off * 1000 << " mm, width / card width " << wratio_min << " .. " << wratio_max);
    CHECK(off < 1e-4f);
    CHECK(wratio_min > 0.8f);
    CHECK(wratio_max < 1.25f);
}

TEST_CASE("groom cards: options are checked (ADR-1133)") {
    const Layer layer = scalp_layer();
    CardOptions o;
    o.atlas_size = 1000;
    CHECK_FALSE(make_cards(layer, o));
    o = {};
    o.width_scale = 0;
    CHECK_FALSE(make_cards(layer, o));
    o = {};
    o.min_strands = 1u << 30;
    CHECK_FALSE(make_cards(layer, o));
    Layer empty = layer;
    empty.strands.clear();
    CHECK_FALSE(make_cards(empty));
    o = {};
    o.segments = 6;
    auto six = make_cards(layer, o);
    REQUIRE(six);
    CHECK(six->mesh.vertices_per_card == 7 * 3);
}

// ADR-1924: the clump tier at runtime.
namespace {
// Front-view opacity of strands drawn with a head `px` pixels tall (0.23 m): each segment
// deposits its area into the pixels it crosses, transmittance multiplies. Returns the mean
// opacity over the pixels `mask` marks (filled when empty: pixels the full groom covers > 5%).
double front_opacity(const StrandBuffer& sb, float px, std::vector<char>& mask) {
    const float pixel = 0.23f / px;
    const float x0 = -0.2f, y0 = -0.25f;
    const int n = static_cast<int>(std::ceil(0.4f / pixel)), m = static_cast<int>(std::ceil(0.5f / pixel));
    std::vector<float> t(static_cast<std::size_t>(n) * m, 1.0f);
    const std::uint32_t per = sb.points_per_strand;
    for (std::uint32_t si = 0; si < sb.strands; ++si)
        for (std::uint32_t j = 0; j + 1 < per; ++j) {
            const math::Vec4 a = sb.points[std::size_t(si) * per + j], b = sb.points[std::size_t(si) * per + j + 1];
            const float len = std::hypot(b.x - a.x, b.y - a.y);
            const int steps = std::max(1, static_cast<int>(std::ceil(len / (0.5f * pixel))));
            // Across the ribbon (camera facing, so across the projected segment): one sample per
            // pixel of width, so card-wide strands cover their whole width.
            const float nx = len > 0 ? -(b.y - a.y) / len : 1.0f, ny = len > 0 ? (b.x - a.x) / len : 0.0f;
            for (int k = 0; k < steps; ++k) {
                const float f = (static_cast<float>(k) + 0.5f) / static_cast<float>(steps);
                const float x = a.x + (b.x - a.x) * f, y = a.y + (b.y - a.y) * f, w = a.w + (b.w - a.w) * f;
                const int across = std::max(1, static_cast<int>(std::ceil(w / pixel)));
                const float cov = std::min(1.0f, (w / static_cast<float>(across)) * (len / static_cast<float>(steps)) / (pixel * pixel));
                for (int q = 0; q < across; ++q) {
                    const float o = w * ((static_cast<float>(q) + 0.5f) / static_cast<float>(across) - 0.5f);
                    const int ix = static_cast<int>(std::floor((x + nx * o - x0) / pixel));
                    const int iy = static_cast<int>(std::floor((y + ny * o - y0) / pixel));
                    if (ix < 0 || iy < 0 || ix >= n || iy >= m) continue;
                    t[std::size_t(iy) * n + ix] *= 1.0f - cov;
                }
            }
        }
    const bool fill = mask.empty();
    if (fill) mask.assign(t.size(), 0);
    double sum = 0;
    std::size_t count = 0;
    for (std::size_t i = 0; i < t.size(); ++i) {
        if (fill) mask[i] = 1.0f - t[i] > 0.05f;
        if (!mask[i]) continue;
        sum += 1.0 - t[i];
        ++count;
    }
    return count ? sum / static_cast<double>(count) : 0.0;
}
} // namespace

TEST_CASE("hair cards: the clump tier keeps a distant head's coverage at a fraction of the points") {
    GroomComponent c;
    c.regions = "scalp";
    const Groom g = build_component_groom(c);
    REQUIRE(!g.layers.empty());
    const Layer& scalp = g.layers[0];
    auto tier = make_clump_tier(scalp);
    REQUIRE(tier);
    CHECK(tier->guides.size() == scalp.guides.size()); // same simulated guides drive it
    CHECK_FALSE(make_clump_tier(Layer{}));
    const auto guides = guide_points(scalp);
    StrandBuffer full, thin, clumps;
    deform_strands(scalp, guides, Lod{}, full);
    MESSAGE(scalp.strands.size() << " strands, " << tier->strands.size() << " clump strands");
    {
        StrandBuffer cfull;
        deform_strands(*tier, guides, Lod{}, cfull);
        MESSAGE("drawn area full " << strand_coverage(full) << " clumps " << strand_coverage(cfull));
        CHECK(strand_coverage(cfull) == doctest::Approx(strand_coverage(full)).epsilon(0.01));
    }
    GroomTier t = GroomTier::Strands;
    float switched = -1;
    for (const float px : {400.0f, 200.0f, 150.0f, 100.0f, 70.0f, 40.0f}) {
        const Lod lod = select_lod(px, 1.0f, scalp.style);
        deform_strands(scalp, guides, lod, thin);
        deform_strands(*tier, guides, Lod{1.0f, lod.max_segments}, clumps);
        std::vector<char> mask;
        const double o_full = front_opacity(full, px, mask);
        const double o_thin = front_opacity(thin, px, mask), o_clumps = front_opacity(clumps, px, mask);
        const GroomTier next = select_tier(scalp, tier->strands.size(), lod, t);
        if (next == GroomTier::Clumps && t == GroomTier::Strands) switched = px;
        t = next;
        MESSAGE(px << " px: opacity full " << o_full << ", LOD strands " << o_thin << " in " << thin.points.size()
                   << " points, clumps " << o_clumps << " in " << clumps.points.size() << " points; tier "
                   << (t == GroomTier::Clumps ? std::string("clumps") : std::string("strands")));
        if (t == GroomTier::Clumps) {
            CHECK(std::abs(o_clumps - o_full) < 0.05); // the full groom's look (ADR-1926: area-matched widths)
            CHECK(clumps.points.size() <= thin.points.size());
        }
    }
    CHECK(switched > 0);
    // Hysteresis: just above the switch the tier holds; well above it hands back.
    const Lod at = select_lod(switched * 1.05f, 1.0f, scalp.style);
    CHECK(select_tier(scalp, tier->strands.size(), at, GroomTier::Clumps) == GroomTier::Clumps);
    CHECK(select_tier(scalp, tier->strands.size(), Lod{}, GroomTier::Clumps) == GroomTier::Strands);
    CHECK(select_tier(scalp, 0, Lod{0.02f, 3}, GroomTier::Strands) == GroomTier::Strands);
    // Sparse layers: few strands per clump even at full count, still strands up close.
    CHECK(select_tier(scalp, scalp.strands.size() / 4, Lod{}, GroomTier::Strands) == GroomTier::Strands);
    CHECK(select_tier(scalp, scalp.strands.size() / 4, Lod{0.9f, 0}, GroomTier::Strands) == GroomTier::Clumps);
}

TEST_CASE("groom LOD: thinned strands keep the full groom's opacity up to a pixel wide (ADR-1926)") {
    GroomComponent c;
    c.regions = "scalp";
    const Groom g = build_component_groom(c);
    REQUIRE(!g.layers.empty());
    const Layer& scalp = g.layers[0];
    const auto guides = guide_points(scalp);
    StrandBuffer full, area, root;
    deform_strands(scalp, guides, Lod{}, full);
    const float widest = std::max(scalp.style.root_width, scalp.style.tip_width);
    float factor = 0; // per-strand width factors
    for (const Strand& sd : scalp.strands) factor = std::max(factor, sd.width);
    for (const float px : {400.0f, 200.0f, 150.0f, 100.0f, 70.0f, 40.0f}) {
        const Lod lod = select_lod(px, 1.0f, scalp.style);
        REQUIRE(lod.max_width > 0.0f);
        Lod old = lod;
        old.max_width = 0.0f; // 1 / sqrt(kept), as before
        deform_strands(scalp, guides, lod, area);
        deform_strands(scalp, guides, old, root);
        std::vector<char> mask;
        const double o_full = front_opacity(full, px, mask);
        const double o_area = front_opacity(area, px, mask), o_root = front_opacity(root, px, mask);
        float w = 0;
        for (const math::Vec4& p : area.points) w = std::max(w, p.w);
        MESSAGE(px << " px: opacity full " << o_full << ", area-kept " << o_area << ", 1/sqrt " << o_root << "; widest "
                   << w * 1e3f << " mm (pixel " << lod.max_width * 1e3f << " mm)");
        CHECK(area.points.size() == root.points.size()); // same strands, only wider
        CHECK(w <= std::max(lod.max_width, widest / std::sqrt(lod.strands)) * factor * 1.001f);
        CHECK(std::abs(o_area - o_full) <= std::abs(o_root - o_full) + 1e-6);
    }
    // Full count: no widening at all.
    const Lod near = select_lod(800.0f, 1.0f, scalp.style);
    CHECK(near.strands == 1.0f);
    CHECK(near.max_width == 0.0f);
}

TEST_CASE("groom cards: the atlas colour texture and the card tier switch (ADR-2308)") {
    const Layer layer = scalp_layer();
    auto made = make_cards(layer);
    REQUIRE(made);
    const CardAtlas& a = made->atlas;
    const std::vector<std::uint8_t> rgba = card_albedo(a);
    REQUIRE(rgba.size() == a.rgba.size());
    std::size_t covered = 0;
    for (std::size_t i = 0; i < rgba.size(); i += 4) {
        // Alpha is the coverage; the colour is a grey lit toward the tip and varied per strand.
        CHECK(rgba[i + 3] == a.rgba[i]);
        CHECK(rgba[i] == rgba[i + 1]);
        CHECK(rgba[i + 1] == rgba[i + 2]);
        if (a.rgba[i] > 127) {
            ++covered;
            CHECK(rgba[i] >= 110);
        }
    }
    CHECK(covered > 0);
    // Without strand shaders always cards; otherwise below the threshold, with hysteresis.
    CHECK(wants_cards(500.0f, 0.0f, false, false));
    CHECK_FALSE(wants_cards(10.0f, 0.0f, true, false));
    CHECK(wants_cards(50.0f, 60.0f, true, false));
    CHECK_FALSE(wants_cards(70.0f, 60.0f, true, false));
    CHECK(wants_cards(70.0f, 60.0f, true, true));
    CHECK_FALSE(wants_cards(80.0f, 60.0f, true, true));
}

TEST_CASE("groom cards: the card mip chain keeps the alpha-tested coverage at every level (ADR-2496)") {
    const Layer layer = scalp_layer();
    auto made = make_cards(layer);
    REQUIRE(made);
    const CardAtlas& a = made->atlas;
    const auto chain = card_albedo_mips(a, 0.5f);
    REQUIRE(chain.size() == std::size_t(std::countr_zero(a.size)) + 1);
    CHECK(chain[0] == card_albedo(a));
    const auto share = [](const std::vector<std::uint8_t>& l) {
        std::size_t k = 0;
        for (std::size_t i = 3; i < l.size(); i += 4) k += l[i] >= 128;
        return double(k) / double(l.size() / 4);
    };
    const double base = share(chain[0]);
    REQUIRE(base > 0.0);
    // A plain 2x2 box filter of level 0 loses most of the thin strands at the cutoff.
    std::size_t boxed = 0;
    const std::uint32_t n = a.size / 2;
    for (std::uint32_t y = 0; y < n; ++y)
        for (std::uint32_t x = 0; x < n; ++x) {
            int s = 0;
            for (std::uint32_t d = 0; d < 4; ++d) s += chain[0][((std::size_t(y * 2 + d / 2) * a.size) + x * 2 + d % 2) * 4 + 3];
            boxed += s >= 4 * 128;
        }
    MESSAGE("covered share: level 0 " << base << ", box level 1 " << double(boxed) / double(n * n));
    for (std::size_t m = 1; m < chain.size(); ++m) {
        const std::uint32_t side = std::max(1u, a.size >> m);
        REQUIRE(chain[m].size() == std::size_t(side) * side * 4);
        if (side >= 16) CHECK(share(chain[m]) == doctest::Approx(base).epsilon(0.15));
        for (std::size_t i = 0; i < chain[m].size(); i += 4) {
            CHECK(chain[m][i] == chain[m][i + 1]);
            if (chain[m][i + 3] >= 128) CHECK(chain[m][i] >= 110); // covered texels keep the strand grey
        }
    }
    CHECK(card_albedo_mips(CardAtlas{}, 0.5f).empty());
}
