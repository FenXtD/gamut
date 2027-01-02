// SPDX-License-Identifier: Apache-2.0
// ADR-2661: the offline hair look development renderer.
#include "gamut/groom/lookdev.hpp"

#include <doctest.h>

#include <cmath>

using namespace gamut;
using namespace gamut::groom;
using math::Vec3;
using math::Vec4;

namespace {

// `count` straight strands along x at height y, spread over z in [z0, z1], `width` metres wide.
StrandBuffer sheet(float y, float z0, float z1, std::uint32_t count, float width, Vec3 color, float x0 = -0.2f, float x1 = 0.2f) {
    StrandBuffer sb;
    sb.points_per_strand = 8;
    sb.strands = count;
    for (std::uint32_t s = 0; s < count; ++s) {
        const float z = count > 1 ? z0 + (z1 - z0) * float(s) / float(count - 1) : z0;
        for (std::uint32_t j = 0; j < 8; ++j) sb.points.push_back(Vec4{x0 + (x1 - x0) * float(j) / 7.0f, y, z, width});
        sb.colors.push_back(color);
    }
    return sb;
}

void append(StrandBuffer& a, const StrandBuffer& b) {
    a.points.insert(a.points.end(), b.points.begin(), b.points.end());
    a.colors.insert(a.colors.end(), b.colors.begin(), b.colors.end());
    a.strands += b.strands;
}

LookdevSettings small() {
    LookdevSettings st;
    st.width = st.height = 96;
    st.shadow_resolution = 256;
    st.dome_lights = 0;
    st.threads = 2;
    return st;
}

struct Floor {
    std::vector<Vec3> p{{-1, 0, -1}, {1, 0, -1}, {1, 0, 1}, {-1, 0, 1}};
    std::vector<std::uint32_t> i{0, 2, 1, 0, 3, 2};
};

float luma(Vec3 c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }

} // namespace

TEST_CASE("ADR-2661: the nearest strand decides a pixel's colour, whatever the draw order") {
    // A red sheet in front of a blue one, seen from above; both fully cover the middle.
    const math::Mat4 view = math::Mat4::look_at({0, 1, 0.001f}, {0, 0, 0}, {0, 0, -1});
    const math::Mat4 vp = math::Mat4::perspective(0.5f, 1.0f, 0.05f, 10.0f) * view;
    StrandBuffer front = sheet(0.2f, -0.2f, 0.2f, 400, 0.008f, {0.6f, 0.02f, 0.02f});
    StrandBuffer back = sheet(0.1f, -0.2f, 0.2f, 400, 0.008f, {0.02f, 0.02f, 0.6f});
    StrandBuffer ab = front, ba = back;
    append(ab, back);
    append(ba, front);
    const LookdevLight light{{0, -1, 0}, {2, 2, 2}, false};
    LookdevImage ia, ib;
    render_lookdev(ab, {}, vp, {0, 1, 0.001f}, {&light, 1}, small(), ia);
    render_lookdev(ba, {}, vp, {0, 1, 0.001f}, {&light, 1}, small(), ib);
    const Vec3 ca = ia.rgb[48 * 96 + 48], cb = ib.rgb[48 * 96 + 48];
    MESSAGE("centre " << ca.x << " " << ca.y << " " << ca.z);
    CHECK(ca.x > ca.z * 2.0f); // red in front wins
    CHECK(std::abs(ca.x - cb.x) < 1e-4f);
    CHECK(std::abs(ca.z - cb.z) < 1e-4f);
    CHECK(ia.hair_alpha[48 * 96 + 48] > 0.99f);
}

TEST_CASE("ADR-2661: hair shadows the surface under it through the deep opacity map, more with more fibres") {
    Floor f;
    LookdevMesh floor;
    floor.positions = f.p, floor.indices = f.i, floor.albedo = {0.5f, 0.5f, 0.5f}, floor.wrap = 0.0f, floor.specular = 0.0f;
    // Look at the floor from a slant, past a thin sheet (left half) and a dense one (right half),
    // lit from straight above; the strands are far narrower than a pixel.
    const Vec3 eye{0, 1.2f, 0.9f};
    const math::Mat4 vp = math::Mat4::perspective(1.3f, 1.0f, 0.05f, 10.0f) * math::Mat4::look_at(eye, {0, 0, 0}, {0, 1, 0});
    StrandBuffer hair = sheet(0.05f, -0.3f, 0.3f, 60, 0.00008f, {0.3f, 0.2f, 0.1f}, -0.6f, -0.1f);
    for (int k = 0; k < 10; ++k) append(hair, sheet(0.05f + 0.004f * float(k), -0.3f, 0.3f, 3000, 0.00008f, {0.3f, 0.2f, 0.1f}, 0.1f, 0.6f));
    const LookdevLight light{math::normalize(Vec3{1, -0.5f, 0}), {3, 3, 3}, true};
    LookdevSettings st = small();
    st.width = st.height = 160;
    st.shadow_resolution = 512;
    LookdevImage lit, shadowed;
    render_lookdev(StrandBuffer{}, {&floor, 1}, vp, eye, {&light, 1}, st, lit);
    render_lookdev(hair, {&floor, 1}, vp, eye, {&light, 1}, st, shadowed);
    // The light comes in low from -x, so each sheet's shadow falls 2x its height further along +x,
    // where the camera sees the floor past the hair. Ten stacked sheets of 3 000 fibres (about
    // 0.4 crossings each) let about exp(-0.55 * 4) of the light through.
    const auto pixel = [&](const LookdevImage& im, Vec3 p) {
        const Vec4 c = vp * Vec4{p.x, p.y, p.z, 1};
        const int x = int((c.x / c.w * 0.5f + 0.5f) * 160), y = int((0.5f - c.y / c.w * 0.5f) * 160);
        return luma(im.rgb[std::size_t(y) * 160 + std::size_t(x)]);
    };
    const float open = pixel(lit, {0.0f, 0, 0}), thin = pixel(shadowed, {0.0f, 0, 0}), dense = pixel(shadowed, {0.7f, 0, 0});
    const float open_dense = pixel(lit, {0.7f, 0, 0});
    const float outside = pixel(shadowed, {0.0f, 0, -0.5f});
    MESSAGE("open " << open << ", under 60 fibres " << thin << ", under 3000 " << dense << ", beside the hair " << outside);
    CHECK(std::abs(outside - open) < 0.02f);
    CHECK(thin < open);
    CHECK(dense < open_dense * 0.6f);
}
