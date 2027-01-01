// SPDX-License-Identifier: Apache-2.0
// Hair cards from a strand groom (ADR-1133).
#include "gamut/groom/cards.hpp"

#include <algorithm>
#include <cmath>
#include <format>

namespace gamut::groom {

using math::Quat;
using math::Vec3;
using math::Vec4;

namespace {

Vec3 unit_or(Vec3 v, Vec3 fallback) noexcept {
    const float l = math::length(v);
    return l > 1e-12f ? v / l : fallback;
}

// Rotates v by the smallest rotation taking unit a onto unit b.
Vec3 transport(Vec3 v, Vec3 a, Vec3 b) noexcept {
    const float c = math::dot(a, b);
    if (c > 0.999999f) return v;
    if (c < -0.999f) return v - a * (2.0f * math::dot(v, a)); // near reversal: mirror (does not happen on hair)
    const Vec3 k = math::cross(a, b);
    return v * c + math::cross(k, v) + k * (math::dot(k, v) / (1.0f + c));
}

struct Frame {
    Vec3 p, t, s, n; // position, tangent (root to tip), side (along the scalp), normal (= t x s)
};

// Frames at every guide point by parallel transport from the root frame (t0, s0).
void guide_frames(std::span<const Vec3> pts, Vec3 s0, std::vector<Frame>& out) {
    const std::size_t n = pts.size();
    out.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const Vec3 a = pts[i == 0 ? 0 : i - 1], b = pts[std::min(i + 1, n - 1)];
        out[i].p = pts[i];
        out[i].t = unit_or(b - a, i ? out[i - 1].t : Vec3{0, -1, 0});
    }
    Vec3 s = unit_or(s0 - out[0].t * math::dot(s0, out[0].t), Vec3{1, 0, 0});
    for (std::size_t i = 0; i < n; ++i) {
        if (i) s = transport(s, out[i - 1].t, out[i].t);
        s = unit_or(s - out[i].t * math::dot(s, out[i].t), s);
        out[i].s = s;
        out[i].n = math::cross(out[i].t, s);
    }
}

// The frame at guide parameter x (point index plus fraction).
Frame frame_at(const std::vector<Frame>& f, float x) noexcept {
    const std::size_t last = f.size() - 1;
    const float c = std::clamp(x, 0.0f, float(last));
    const std::size_t i = std::min(std::size_t(c), last == 0 ? 0 : last - 1);
    const float a = last == 0 ? 0.0f : c - float(i);
    const Frame& p = f[i];
    const Frame& q = f[std::min(i + 1, last)];
    Frame r;
    r.p = p.p + (q.p - p.p) * a;
    r.t = unit_or(p.t + (q.t - p.t) * a, p.t);
    Vec3 s = p.s + (q.s - p.s) * a;
    r.s = unit_or(s - r.t * math::dot(s, r.t), p.s);
    r.n = math::cross(r.t, r.s);
    return r;
}

Vec3 root_side(const Guide& g, Vec3 t0) noexcept {
    // Side along the scalp: perpendicular to the root normal and the tangent.
    const Vec3 s = math::cross(unit_or(g.normal, Vec3{0, 1, 0}), t0);
    return unit_or(s, unit_or(math::cross(Vec3{0, 1, 0}, t0), Vec3{1, 0, 0}));
}

std::uint32_t hash32(std::uint32_t x) noexcept {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

} // namespace

Result<HairCards> make_cards(const Layer& layer, const CardOptions& o) {
    const auto fail = [&](std::string m) { return make_error(ErrorCode::InvalidArgument, std::format("cards '{}': {}", layer.name, m)); };
    if (o.segments > kMaxGuideSegments) return fail("segments must be 0 .. 128");
    if (!(o.width_scale >= 0.25f && o.width_scale <= 4.0f)) return fail("width_scale must be 0.25 .. 4");
    if (!(o.coverage >= 0.5f && o.coverage <= 1.0f)) return fail("coverage must be 0.5 .. 1");
    if (!(o.min_width > 0.0f) || !(o.max_width >= o.min_width) || !(o.bend >= 0.0f && o.bend <= 1.0f))
        return fail("widths must be 0 < min_width <= max_width and bend 0 .. 1");
    if (o.atlas_size < 64 || o.atlas_size > 8192 || (o.atlas_size & (o.atlas_size - 1)) != 0) return fail("atlas_size must be a power of two, 64 .. 8192");
    if (o.atlas_tiles < 1 || o.atlas_tiles > 16 || o.atlas_size / o.atlas_tiles < 16) return fail("atlas_tiles must be 1 .. 16 with tiles of 16 texels or more");
    if (layer.guides.empty() || layer.strands.empty()) return fail("the layer has no guides or strands (call build_strands)");

    // Rest render strands, exactly as drawn at LOD 0.
    StrandBuffer rest;
    deform_strands(layer, guide_points(layer), Lod{}, rest);
    const std::uint32_t pps = rest.points_per_strand;
    if (pps < 2 || rest.strands != layer.strands.size()) return fail("could not cook the rest strands");

    std::vector<std::vector<std::uint32_t>> members(layer.guides.size());
    for (std::uint32_t i = 0; i < rest.strands; ++i) {
        const std::uint32_t c = layer.strands[i].clump;
        if (c < members.size()) members[c].push_back(i);
    }

    HairCards out;
    CardMesh& M = out.mesh;
    const std::uint32_t T = o.atlas_tiles, tile_px = o.atlas_size / T, ntiles = T * T;
    M.vertices_per_card = 0;
    std::vector<Frame> fr;
    struct Card {
        std::uint32_t guide;
        std::vector<Frame> st; // station frames
        std::vector<float> half;
        float x_per_station;
    };
    std::vector<Card> cards;
    std::vector<std::vector<float>> bucket;
    for (std::uint32_t g = 0; g < layer.guides.size(); ++g) {
        if (members[g].size() < std::max<std::uint32_t>(o.min_strands, 1)) continue;
        const Guide& G = layer.guides[g];
        if (G.points.size() < 2) continue;
        const std::uint32_t segs = std::uint32_t(G.points.size() - 1);
        const std::uint32_t m = o.segments ? o.segments : segs;
        guide_frames(G.points, root_side(G, unit_or(G.points[1] - G.points[0], Vec3{0, -1, 0})), fr);
        Card c;
        c.guide = g;
        c.x_per_station = float(segs) / float(m);
        c.st.resize(m + 1);
        for (std::uint32_t k = 0; k <= m; ++k) c.st[k] = frame_at(fr, float(k) * c.x_per_station);
        // Lateral spread of the clump's strand points per station.
        bucket.assign(m + 1, {});
        const std::uint32_t window = 2 + m / 10;
        for (const std::uint32_t si : members[g]) {
            const float len = std::clamp(layer.strands[si].length, 0.05f, 1.0f);
            for (std::uint32_t j = 0; j < pps; ++j) {
                const Vec3 p = rest.points[std::size_t(si) * pps + j].xyz();
                const float guess = float(j) / float(pps - 1) * len * float(m);
                const std::uint32_t k0 = std::uint32_t(std::max(0.0f, guess - float(window)));
                const std::uint32_t k1 = std::min<std::uint32_t>(m, std::uint32_t(guess) + window + 1);
                float best = 1e30f, bt = 0;
                for (std::uint32_t k = k0; k < k1 && k < m; ++k) {
                    const Vec3 a = c.st[k].p, b = c.st[k + 1].p, ab = b - a;
                    const float l2 = math::dot(ab, ab);
                    const float t = l2 > 0 ? std::clamp(math::dot(p - a, ab) / l2, 0.0f, 1.0f) : 0.0f;
                    const Vec3 q = a + ab * t;
                    const float d2 = math::dot(p - q, p - q);
                    if (d2 < best) best = d2, bt = float(k) + t;
                }
                const Frame f = frame_at(c.st, bt);
                const std::uint32_t kb = std::min<std::uint32_t>(m, std::uint32_t(std::lround(bt)));
                bucket[kb].push_back(std::fabs(math::dot(p - f.p, f.s)));
            }
        }
        c.half.assign(m + 1, 0.0f);
        std::vector<float> tmp;
        for (std::uint32_t k = 0; k <= m; ++k) {
            tmp.clear();
            for (std::uint32_t q = k ? k - 1 : 0; q <= std::min(m, k + 1); ++q) tmp.insert(tmp.end(), bucket[q].begin(), bucket[q].end());
            float h = 0;
            if (!tmp.empty()) {
                const std::size_t at = std::min(tmp.size() - 1, std::size_t(o.coverage * float(tmp.size() - 1) + 0.5f));
                std::nth_element(tmp.begin(), tmp.begin() + std::ptrdiff_t(at), tmp.end());
                h = tmp[at];
            }
            c.half[k] = std::clamp(h * o.width_scale + layer.style.root_width, 0.5f * o.min_width, 0.5f * o.max_width);
        }
        // Smooth along the card (1-2-1), keeping the minimum.
        std::vector<float> sm = c.half;
        for (std::uint32_t k = 1; k < m; ++k) sm[k] = std::max(0.25f * (c.half[k - 1] + 2 * c.half[k] + c.half[k + 1]), 0.5f * o.min_width);
        c.half = std::move(sm);
        cards.push_back(std::move(c));
    }
    if (cards.empty()) return fail("no clump has enough strands for a card");

    // Mesh and binding.
    out.atlas.size = o.atlas_size;
    out.atlas.tiles = T;
    out.atlas.rgba.assign(std::size_t(o.atlas_size) * o.atlas_size * 4, 0);
    std::vector<std::int64_t> tile_rep(ntiles, -1);
    for (std::size_t ci = 0; ci < cards.size(); ++ci) {
        const Card& c = cards[ci];
        const std::uint32_t m = std::uint32_t(c.st.size() - 1);
        const std::uint32_t tile = hash32(std::uint32_t(ci) * 2654435761u + layer.seed) % ntiles;
        if (tile_rep[tile] < 0) tile_rep[tile] = std::int64_t(ci);
        const float tx0 = float(tile % T * tile_px), ty0 = float(tile / T * tile_px), inset = 0.5f;
        const auto base = std::uint32_t(M.positions.size());
        Vec3 col{0, 0, 0};
        for (const std::uint32_t si : members[c.guide]) col += rest.colors[si];
        col = col / float(members[c.guide].size());
        float widest = 0;
        for (std::uint32_t k = 0; k <= m; ++k) {
            const Frame& f = c.st[k];
            widest = std::max(widest, 2 * c.half[k]);
            for (int a = 0; a < 3; ++a) {
                const float u = float(a - 1) * c.half[k];
                const float lift = a == 1 ? o.bend * c.half[k] : 0.0f;
                const Vec3 off{0, u, lift};
                M.positions.push_back(f.p + f.s * off.y + f.n * off.z);
                M.normals.push_back(f.n);
                M.tangents.push_back(Vec4{f.t, 1.0f});
                const float px = tx0 + inset + float(a) * 0.5f * (float(tile_px) - 2 * inset);
                const float py = ty0 + inset + float(k) / float(m) * (float(tile_px) - 2 * inset);
                M.uvs.push_back({px / float(o.atlas_size), py / float(o.atlas_size)});
                M.colors.push_back(col);
                M.guide.push_back(c.guide);
                M.station.push_back(float(k) * c.x_per_station);
                M.offset.push_back(off);
            }
        }
        for (std::uint32_t k = 0; k < m; ++k)
            for (std::uint32_t a = 0; a < 2; ++a) {
                const std::uint32_t p0 = base + k * 3 + a, p1 = p0 + 1, q0 = p0 + 3, q1 = q0 + 1;
                M.indices.insert(M.indices.end(), {p0, q0, p1, p1, q0, q1});
            }
        M.card_guide.push_back(c.guide);
        M.card_tile.push_back(tile);
        M.card_width.push_back(widest);
        float mean = 0;
        for (const float h : c.half) mean += 2 * h;
        M.card_mean_width.push_back(mean / float(c.half.size()));
        M.strands_covered += std::uint32_t(members[c.guide].size());
    }
    M.vertices_per_card = 0; // cards differ in station count when guides do
    if (!cards.empty() && M.positions.size() == cards.size() * cards[0].st.size() * 3) M.vertices_per_card = std::uint32_t(cards[0].st.size() * 3);

    // Atlas: each used tile is baked from its first card's own strands, in that card's space.
    std::vector<float> depth(out.atlas.rgba.size() / 4, -1e30f), alpha(out.atlas.rgba.size() / 4, 0.0f);
    for (std::uint32_t tile = 0; tile < ntiles; ++tile) {
        if (tile_rep[tile] < 0) continue;
        const Card& c = cards[std::size_t(tile_rep[tile])];
        const std::uint32_t m = std::uint32_t(c.st.size() - 1);
        float hmax = 0;
        for (const float h : c.half) hmax = std::max(hmax, h);
        const float tx0 = float(tile % T * tile_px), ty0 = float(tile / T * tile_px), span = float(tile_px);
        const std::uint32_t window = 2 + m / 10;
        for (const std::uint32_t si : members[c.guide]) {
            const float len = std::clamp(layer.strands[si].length, 0.05f, 1.0f);
            const std::uint8_t sid = std::uint8_t(1 + hash32(layer.strands[si].seed + si) % 255);
            struct Q {
                float x, y, d, r, along;
            };
            std::vector<Q> pts(pps);
            for (std::uint32_t j = 0; j < pps; ++j) {
                const Vec4 P = rest.points[std::size_t(si) * pps + j];
                const Vec3 p = P.xyz();
                const float guess = float(j) / float(pps - 1) * len * float(m);
                const std::uint32_t k0 = std::uint32_t(std::max(0.0f, guess - float(window)));
                const std::uint32_t k1 = std::min<std::uint32_t>(m, std::uint32_t(guess) + window + 1);
                float best = 1e30f, bt = 0;
                for (std::uint32_t k = k0; k < k1 && k < m; ++k) {
                    const Vec3 a = c.st[k].p, ab = c.st[k + 1].p - a;
                    const float l2 = math::dot(ab, ab);
                    const float t = l2 > 0 ? std::clamp(math::dot(p - a, ab) / l2, 0.0f, 1.0f) : 0.0f;
                    const Vec3 q = a + ab * t;
                    const float d2 = math::dot(p - q, p - q);
                    if (d2 < best) best = d2, bt = float(k) + t;
                }
                const Frame f = frame_at(c.st, bt);
                const std::uint32_t kl = std::min(m, std::uint32_t(bt)), kr = std::min(m, kl + 1);
                const float h = c.half[kl] + (c.half[kr] - c.half[kl]) * (bt - float(kl));
                const float u = math::dot(p - f.p, f.s) / h; // -1 .. 1 across the card
                pts[j] = {tx0 + (0.5f + 0.5f * u) * span, ty0 + bt / float(m) * span, math::dot(p - f.p, f.n) / hmax,
                          std::max(0.5f * P.w / (2 * h) * span, 0.5f * o.min_texel_width), float(j) / float(pps - 1)};
            }
            for (std::uint32_t j = 0; j + 1 < pps; ++j) {
                const Q a = pts[j], b = pts[j + 1];
                const float r = std::max(a.r, b.r);
                const int x0 = std::max(int(tx0), int(std::floor(std::min(a.x, b.x) - r - 1)));
                const int x1 = std::min(int(tx0 + span) - 1, int(std::ceil(std::max(a.x, b.x) + r + 1)));
                const int y0 = std::max(int(ty0), int(std::floor(std::min(a.y, b.y) - r - 1)));
                const int y1 = std::min(int(ty0 + span) - 1, int(std::ceil(std::max(a.y, b.y) + r + 1)));
                const float ex = b.x - a.x, ey = b.y - a.y, l2 = ex * ex + ey * ey;
                for (int y = y0; y <= y1; ++y)
                    for (int x = x0; x <= x1; ++x) {
                        const float cx = float(x) + 0.5f - a.x, cy = float(y) + 0.5f - a.y;
                        const float t = l2 > 0 ? std::clamp((cx * ex + cy * ey) / l2, 0.0f, 1.0f) : 0.0f;
                        const float dx = cx - ex * t, dy = cy - ey * t;
                        const float cov = std::clamp(r + 0.5f - std::sqrt(dx * dx + dy * dy), 0.0f, 1.0f);
                        if (cov <= 0) continue;
                        const std::size_t pi = std::size_t(y) * o.atlas_size + std::size_t(x);
                        alpha[pi] = 1.0f - (1.0f - alpha[pi]) * (1.0f - cov);
                        const float d = a.d + (b.d - a.d) * t;
                        if (cov >= 0.5f && d > depth[pi]) {
                            depth[pi] = d;
                            std::uint8_t* px = out.atlas.rgba.data() + pi * 4;
                            px[1] = std::uint8_t(std::clamp(128.0f + 127.0f * d, 1.0f, 255.0f));
                            px[2] = std::uint8_t(std::clamp((a.along + (b.along - a.along) * t) * 255.0f, 0.0f, 255.0f));
                            px[3] = sid;
                        }
                    }
            }
        }
    }
    for (std::size_t pi = 0; pi < alpha.size(); ++pi) {
        std::uint8_t* px = out.atlas.rgba.data() + pi * 4;
        px[0] = std::uint8_t(std::lround(std::clamp(alpha[pi], 0.0f, 1.0f) * 255.0f));
        if (px[0] && px[1] == 0) px[1] = 128; // thin coverage only: on the card
    }
    return out;
}

Layer clump_strand_layer(const Layer& layer, const CardMesh& cards) {
    Layer out;
    out.name = layer.name + "_clumps";
    out.region = layer.region;
    out.seed = layer.seed;
    out.style = layer.style;
    Style& st = out.style;
    st.curl_radius = 0, st.curl_frequency = 0, st.frizz = 0, st.clump = 0, st.sub_clump = 0;
    st.length_variation = 0;
    st.render_segments = 0;
    out.guides = layer.guides;
    const float root = std::max(layer.style.root_width, 1e-6f);
    for (std::size_t c = 0; c < cards.cards(); ++c) {
        Strand s;
        const std::uint32_t g = cards.card_guide[c];
        s.guides = {g, g, g};
        s.weights = {1.0f, 0.0f, 0.0f};
        s.clump = g;
        s.length = 1.0f;
        // Strands taper root to tip by tip_width / root_width; scale so the mean matches the card.
        const float taper = 0.5f * (1.0f + layer.style.tip_width / root);
        s.width = cards.card_mean_width.size() > c ? cards.card_mean_width[c] / (root * taper) : 1.0f;
        s.seed = std::uint32_t(c);
        s.color = Vec3{1, 1, 1};
        out.strands.push_back(s);
    }
    st.max_strands = std::max<std::uint32_t>(st.max_strands, std::uint32_t(out.strands.size()));
    return out;
}

Result<Layer> make_clump_tier(const Layer& layer) {
    if (layer.strands.empty() || layer.guides.empty()) return Error{ErrorCode::InvalidArgument, "layer has no strands"};
    CardOptions o;
    o.atlas_size = 64, o.atlas_tiles = 1; // only the mesh's widths are used
    auto cards = make_cards(layer, o);
    if (!cards) return cards.error();
    const CardMesh& m = cards->mesh;
    if (m.cards() < 8 || static_cast<double>(m.strands_covered) < 0.8 * static_cast<double>(layer.strands.size()))
        return Error{ErrorCode::InvalidArgument, "clumps too small for a clump tier"};
    Layer tier = clump_strand_layer(layer, m);
    // ADR-1926: card-wide strands overlap into a near-opaque shell (0.96 front-on opacity on the
    // default scalp against 0.69 for its strands). Narrow them to the strands' drawn area
    // (width x length summed), which is what sets the opacity of hair seen from afar.
    const auto rest = guide_points(layer);
    StrandBuffer a, b;
    deform_strands(layer, rest, Lod{}, a);
    deform_strands(tier, rest, Lod{}, b);
    const double want = strand_coverage(a), have = strand_coverage(b);
    if (want > 0 && have > want)
        for (Strand& sd : tier.strands) sd.width *= static_cast<float>(want / have);
    return tier;
}

GroomTier select_tier(const Layer& layer, std::size_t clump_strands, const Lod& lod, GroomTier previous) noexcept {
    // A layer drawn at full count stays strands however few strands share a clump (sparse
    // eyebrows or stubble would otherwise turn into clumps up close).
    if (clump_strands == 0 || !(lod.strands < 1.0f)) return GroomTier::Strands;
    const double kept = static_cast<double>(std::clamp(lod.strands, 0.0f, 1.0f)) * static_cast<double>(layer.strands.size());
    const double per = kept / static_cast<double>(clump_strands);
    if (previous == GroomTier::Clumps) return per > kClumpTierStrands * 1.25 ? GroomTier::Strands : GroomTier::Clumps;
    return per < kClumpTierStrands ? GroomTier::Clumps : GroomTier::Strands;
}

double strand_coverage(const StrandBuffer& strands) noexcept {
    const std::uint32_t per = strands.points_per_strand;
    double sum = 0;
    if (per < 2) return 0;
    for (std::uint32_t s = 0; s < strands.strands; ++s)
        for (std::uint32_t j = 0; j + 1 < per; ++j) {
            const math::Vec4 a = strands.points[std::size_t(s) * per + j], b = strands.points[std::size_t(s) * per + j + 1];
            const Vec3 d{b.x - a.x, b.y - a.y, b.z - a.z};
            sum += static_cast<double>(length(d)) * 0.5 * static_cast<double>(a.w + b.w);
        }
    return sum;
}

void deform_cards(const Layer& layer, const CardMesh& mesh, std::span<const Vec3> guides, Quat head,
                  std::vector<Vec3>& positions, std::vector<Vec3>& normals) {
    positions.resize(mesh.positions.size());
    normals.resize(mesh.normals.size());
    // Offsets of each guide in the flattened guide points.
    std::vector<std::size_t> first(layer.guides.size() + 1, 0);
    for (std::size_t g = 0; g < layer.guides.size(); ++g) first[g + 1] = first[g] + layer.guides[g].points.size();
    std::vector<Frame> now;
    std::uint32_t current = 0xFFFFFFFFu;
    for (std::size_t v = 0; v < mesh.positions.size(); ++v) {
        const std::uint32_t g = mesh.guide[v];
        if (g != current) {
            current = g;
            const Guide& G = layer.guides[g];
            if (first[g + 1] > guides.size()) return; // too few guide points: leave the rest
            const std::span<const Vec3> pts = guides.subspan(first[g], G.points.size());
            const Vec3 t0r = unit_or(G.points[1] - G.points[0], Vec3{0, -1, 0});
            const Vec3 s0r = root_side(G, t0r);
            // Head turn, then the smallest turn onto the moved root tangent.
            const Vec3 t0h = head.rotate(t0r), s0h = head.rotate(s0r);
            const Vec3 t0c = unit_or(pts[1] - pts[0], t0h);
            guide_frames(pts, transport(s0h, t0h, t0c), now);
        }
        const Frame f = frame_at(now, mesh.station[v]);
        const Vec3 o = mesh.offset[v];
        positions[v] = f.p + f.t * o.x + f.s * o.y + f.n * o.z;
        normals[v] = f.n;
    }
}

std::vector<std::uint8_t> card_albedo(const CardAtlas& atlas) {
    std::vector<std::uint8_t> out(atlas.rgba.size(), 0);
    for (std::size_t i = 0; i + 3 < atlas.rgba.size(); i += 4) {
        const float cover = atlas.rgba[i] / 255.0f;
        const float along = atlas.rgba[i + 2] / 255.0f;
        const float id = atlas.rgba[i + 3] / 255.0f;
        // Roots 55 % as bright as the tips, and +-8 % per strand.
        const float shade = std::clamp((0.55f + 0.45f * along) * (0.92f + 0.16f * id), 0.0f, 1.0f);
        const auto v = static_cast<std::uint8_t>(std::lround(shade * 255.0f));
        out[i] = out[i + 1] = out[i + 2] = cover > 0.0f ? v : 0;
        out[i + 3] = atlas.rgba[i];
    }
    return out;
}

std::vector<std::vector<std::uint8_t>> card_albedo_mips(const CardAtlas& atlas, float alpha_cutoff) {
    std::vector<std::vector<std::uint8_t>> chain;
    const std::uint32_t n0 = atlas.size;
    if (n0 == 0 || (n0 & (n0 - 1)) != 0 || atlas.rgba.size() != std::size_t(n0) * n0 * 4) return chain;
    const float cut = std::clamp(alpha_cutoff, 1.0f / 255.0f, 1.0f);
    const auto share = [&](const std::vector<float>& a, float scale) {
        std::size_t k = 0;
        for (const float v : a) k += std::min(1.0f, v * scale) >= cut;
        return a.empty() ? 0.0 : double(k) / double(a.size());
    };
    chain.push_back(card_albedo(atlas));
    std::vector<float> grey(std::size_t(n0) * n0), alpha(grey.size());
    for (std::size_t i = 0; i < grey.size(); ++i) {
        grey[i] = chain[0][i * 4] / 255.0f;
        alpha[i] = chain[0][i * 4 + 3] / 255.0f;
    }
    const double target = share(alpha, 1.0f);
    for (std::uint32_t n = n0 / 2; n >= 1; n /= 2) {
        const std::uint32_t p = n * 2;
        std::vector<float> g(std::size_t(n) * n), a(std::size_t(n) * n);
        for (std::uint32_t y = 0; y < n; ++y)
            for (std::uint32_t x = 0; x < n; ++x) {
                float sa = 0, sg = 0;
                for (std::uint32_t dy = 0; dy < 2; ++dy)
                    for (std::uint32_t dx = 0; dx < 2; ++dx) {
                        const std::size_t i = std::size_t(y * 2 + dy) * p + (x * 2 + dx);
                        sa += alpha[i];
                        sg += grey[i] * alpha[i];
                    }
                a[std::size_t(y) * n + x] = 0.25f * sa;
                g[std::size_t(y) * n + x] = sa > 0 ? sg / sa : 0.0f;
            }
        // Smallest scale whose covered share reaches level 0's (bisection; share grows with scale).
        float lo = 1.0f, hi = 1.0f;
        if (share(a, 1.0f) < target) {
            while (hi < 64.0f && share(a, hi) < target) hi *= 2.0f;
            for (int it = 0; it < 20; ++it) {
                const float mid = 0.5f * (lo + hi);
                (share(a, mid) < target ? lo : hi) = mid;
            }
        }
        std::vector<std::uint8_t> out(std::size_t(n) * n * 4);
        for (std::size_t i = 0; i < a.size(); ++i) {
            a[i] = std::min(1.0f, a[i] * hi);
            const auto v = static_cast<std::uint8_t>(std::lround(std::clamp(g[i], 0.0f, 1.0f) * 255.0f));
            out[i * 4] = out[i * 4 + 1] = out[i * 4 + 2] = v;
            out[i * 4 + 3] = static_cast<std::uint8_t>(std::lround(a[i] * 255.0f));
        }
        chain.push_back(std::move(out));
        grey = std::move(g);
        alpha = std::move(a);
    }
    return chain;
}

bool wants_cards(float pixels, float card_pixels, bool strand_shaders, bool previous) noexcept {
    if (!strand_shaders) return true;
    if (!(card_pixels > 0.0f) || !std::isfinite(pixels)) return false;
    return pixels < (previous ? card_pixels * 1.25f : card_pixels);
}

} // namespace gamut::groom
