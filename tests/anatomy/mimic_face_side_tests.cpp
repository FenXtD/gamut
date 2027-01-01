// MIMIC per-side face shapes (ADR-0723): Params::face_side, like girth_side for the face.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"
#include <doctest.h>
#include <algorithm>
#include <cmath>
#include <ostream>
#include <string>
#include <string_view>

using namespace gamut;
using namespace gamut::anatomy;
using math::Vec3;

namespace {
Vec3 at(const Body& b, std::string_view name) {
    for (const auto& j : b.joints)
        if (j.name == name) return j.world_position;
    FAIL("missing joint");
    return {};
}
std::size_t shape(std::string_view name) {
    const int i = mimic::face_shape_index(name);
    REQUIRE(i >= 0);
    return std::size_t(i);
}
// Largest outward (left, +x) and inward (right, also +x) move of a nose-height vertex against `base`.
std::pair<float, float> nose_moves(const Body& base, const Body& b) {
    const Vec3 e = at(base, "Eye.L"), r = at(base, "Eye.R");
    const float cx = 0.5f * (e.x + r.x), ey = 0.5f * (e.y + r.y);
    float out_l = 0, in_r = 0;
    for (std::size_t v = 0; v < base.positions.size(); ++v) {
        const Vec3 q = base.positions[v];
        if (q.y < ey - 0.065f || q.y > ey - 0.020f || std::fabs(q.x - cx) > 0.030f || q.z < e.z) continue;
        const float dx = b.positions[v].x - q.x;
        if (q.x > cx) out_l = std::max(out_l, dx);
        else in_r = std::max(in_r, dx);
    }
    return {out_l, in_r};
}
} // namespace

TEST_CASE("MIMIC face_side: zero is symmetric; a side value shapes each half (ADR-0723)") {
    const Body base = mimic::generate();
    mimic::Params zero;
    zero.face_side.fill(0.0f);
    CHECK(mimic::generate(zero).positions == base.positions);

    // The eyes: face_side.eye_height 0.5 raises the left eye and lowers the right one.
    mimic::Params eh;
    eh.face_side[shape("eye_height")] = 0.5f;
    const Body b = mimic::generate(eh);
    const float dy = (at(b, "Eye.L").y - at(b, "Eye.R").y) * 1000.0f;
    MESSAGE("eye height difference ", dy, " mm");
    CHECK(dy > 1.5f);
    CHECK(dy < 5.0f);
    CHECK(validate(b).empty());

    // The nose: the left nostril widens, the right one narrows.
    mimic::Params nw;
    nw.face_side[shape("nose_width")] = 0.5f;
    const auto [out_l, in_r] = nose_moves(base, mimic::generate(nw));
    MESSAGE("nose: left side out ", 1000 * out_l, " mm, right side in ", 1000 * in_r, " mm");
    CHECK(out_l > 0.0005f);
    CHECK(in_r > 0.0005f);

    // Clamped to 0.5; the negative value mirrors the positive one.
    mimic::Params big = eh;
    big.face_side[shape("eye_height")] = 5.0f;
    CHECK(mimic::generate(big).positions == b.positions);
    mimic::Params neg;
    neg.face_side[shape("eye_height")] = -0.5f;
    const Body m = mimic::generate(neg);
    CHECK((at(m, "Eye.R").y - at(m, "Eye.L").y) * 1000.0f == doctest::Approx(dy).epsilon(0.05));
}

TEST_CASE("MIMIC face_side: round-trips through .gbody text and adds to natural asymmetry") {
    mimic::Design d;
    d.raw.face_side[shape("mouth_width")] = -0.25f;
    d.raw.face_side[shape("cheekbones")] = 0.125f;
    const std::string text = mimic::write_text(d);
    CHECK(text.find("face_side.mouth_width -0.25") != std::string::npos);
    const mimic::TextResult r = mimic::parse_text(text);
    CHECK(r.warnings.empty());
    CHECK(r.design.raw.face_side == d.raw.face_side);
    CHECK(mimic::write_text(mimic::Design{}).find("face_side") == std::string::npos);
    // With natural asymmetry on, face_side still moves the face.
    mimic::Params a;
    a.asymmetry = 1.0f;
    mimic::Params s = a;
    s.face_side[shape("eye_height")] = 0.3f;
    CHECK(!(mimic::generate(a).positions == mimic::generate(s).positions));
}

namespace {
// Each brow's root extent and mid-arc height in eye-local mm (ADR-1365): side 0 is the left (+x).
struct BrowSideStats {
    float head[2]{}, tail[2]{}, mid[2]{};
    std::size_t hairs[2]{};
    std::uint32_t first{0};
};
BrowSideStats brow_side_stats(const Body& b) {
    const BodyPart *brows = nullptr, *sclera = nullptr;
    for (const BodyPart& p : b.parts) {
        if (p.name == "eye_brows") brows = &p;
        if (p.name == "eye_sclera") sclera = &p;
    }
    REQUIRE(brows);
    REQUIRE(sclera);
    Vec3 eye[2]{};
    int n[2]{};
    for (std::uint32_t i = 0; i < sclera->index_count; ++i) {
        const Vec3 q = b.positions[b.indices[sclera->first_index + i]];
        const int k = q.x >= 0 ? 0 : 1;
        eye[k] = eye[k] + q, ++n[k];
    }
    eye[0] = eye[0] / float(n[0]), eye[1] = eye[1] / float(n[1]);
    const float mm = std::abs(eye[0].x - eye[1].x) / 63.0f;
    BrowSideStats st;
    std::uint32_t v0 = ~0u;
    for (std::uint32_t i = 0; i < brows->index_count; ++i) v0 = std::min(v0, b.indices[brows->first_index + i]);
    st.first = v0;
    float sum[2]{};
    int m[2]{};
    for (int k = 0; k < 2; ++k) st.head[k] = 1e9f, st.tail[k] = -1e9f;
    for (std::size_t v = v0; v + 7 < b.positions.size(); v += 8) {
        const Vec3 r = (b.positions[v] + b.positions[v + 1]) * 0.5f;
        const int k = r.x >= 0 ? 0 : 1;
        const float sg = k == 0 ? 1.0f : -1.0f;
        const float xl = (r.x - eye[k].x) * sg / mm, yl = (r.y - eye[k].y) / mm;
        ++st.hairs[k];
        st.head[k] = std::min(st.head[k], xl), st.tail[k] = std::max(st.tail[k], xl);
        if (xl > 5 && xl < 12) sum[k] += yl, ++m[k];
    }
    for (int k = 0; k < 2; ++k) {
        REQUIRE(m[k] > 10);
        st.mid[k] = sum[k] / float(m[k]);
    }
    return st;
}
} // namespace

TEST_CASE("MIMIC brows: head and tail positions move, and the two brows can differ (ADR-1365)") {
    const Body base = mimic::generate(mimic::Params{});
    const BrowSideStats s0 = brow_side_stats(base);
    // The default groom is the ADR-0616 arc on both sides: -17 .. +24 mm, mirrored.
    CHECK(s0.hairs[0] == 650);
    CHECK(s0.hairs[1] == 650);
    CHECK(s0.head[0] == doctest::Approx(-17.0f).epsilon(0.05));
    CHECK(s0.tail[0] == doctest::Approx(24.0f).epsilon(0.05));
    CHECK(std::abs(s0.mid[0] - s0.mid[1]) < 0.5f);

    mimic::Params p;
    p.brows.inner = 1.0f; // 4 mm toward the nose
    p.brows.outer = 1.0f; // 6 mm longer tail
    const Body moved = mimic::generate(p);
    const BrowSideStats s1 = brow_side_stats(moved);
    CHECK(s1.head[0] < s0.head[0] - 3.0f);
    CHECK(s1.head[1] < s0.head[1] - 3.0f);
    CHECK(s1.tail[0] > s0.tail[0] + 4.5f);
    CHECK(s1.first == s0.first);
    CHECK(std::equal(base.positions.begin(), base.positions.begin() + std::ptrdiff_t(s0.first), moved.positions.begin()));
    CHECK(validate(moved).empty());

    mimic::Params sided;
    sided.brow_side.height = 0.5f; // left 2.5 mm up, right 2.5 mm down
    sided.brow_side.inner = 0.5f;  // left head 2 mm nearer the nose, right 2 mm farther
    const Body sb = mimic::generate(sided);
    CHECK(sb.brow_side == sided.brow_side);
    const BrowSideStats s2 = brow_side_stats(sb);
    CHECK(s2.mid[0] - s2.mid[1] > 3.5f);
    CHECK(s2.mid[0] - s2.mid[1] < 6.5f);
    CHECK(s2.head[0] < s2.head[1] - 3.0f);
    CHECK(validate(sb).empty());
    // The hairs still move with the brow expressions on both sides.
    std::size_t rows[2]{};
    for (const Expression& e : expressions(sb))
        if (e.name == "browInnerUp")
            for (const std::uint32_t i : e.indices)
                if (i >= s2.first) ++rows[sb.positions[i].x >= 0 ? 0 : 1];
    CHECK(rows[0] > 200);
    CHECK(rows[1] > 200);

    // brow_for_side, clamping, text and the design tools.
    CHECK(brow_for_side(BrowShape{}, BrowSide{0.1f, 0, 0.5f}, 0).height == doctest::Approx(0.5f));
    CHECK(brow_for_side(BrowShape{}, BrowSide{0.1f, 0, 0.5f}, 1).thickness == doctest::Approx(0.9f));
    CHECK(BrowSide{1.0f, -2.0f, std::nanf(""), 0, 0, 0}.clamped() == BrowSide{0.2f, -0.5f, 0, 0, 0, 0});
    mimic::Design d;
    d.raw.brows.inner = -0.25f;
    d.raw.brow_side.arch = 0.375f;
    const std::string txt = mimic::write_text(d);
    CHECK(txt.find("brow.inner -0.25") != std::string::npos);
    CHECK(txt.find("brow_side.arch 0.375") != std::string::npos);
    const auto r = mimic::parse_text(txt);
    CHECK(r.warnings.empty());
    CHECK(r.design.raw.brows == d.raw.brows);
    CHECK(r.design.raw.brow_side == d.raw.brow_side);
    CHECK(mimic::mirror(d, mimic::MirrorMode::Flip).raw.brow_side.arch == -0.375f);
    CHECK(mimic::mirror(d, mimic::MirrorMode::Symmetric).raw.brow_side == BrowSide{});
    CHECK(mimic::brow_side_controls().size() == 6);
    CHECK(mimic::brow_side_control_index("outer") >= 0);
}
