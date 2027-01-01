// ADR-2315: the software raster for far, dense hair.
#include "gamut/groom/raster.hpp"

#include <doctest.h>

#include <cmath>
#include <ostream>

using namespace gamut;
using namespace gamut::groom;
using math::Vec3;
using math::Vec4;

namespace {

RasterCamera camera_at(float distance, std::uint32_t size = 64) {
    const math::Mat4 view = math::Mat4::look_at({0.0f, 0.0f, distance}, {0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f});
    const math::Mat4 proj = math::Mat4::perspective(0.8f, 1.0f, 0.1f, 100.0f);
    return make_raster_camera(view, proj, {0.0f, 0.0f, distance}, size, size);
}

// `count` copies of one straight strand from a to b.
StrandBuffer strands_between(Vec3 a, Vec3 b, float width, std::uint32_t count, std::uint32_t points = 9) {
    StrandBuffer s;
    s.points_per_strand = points;
    s.strands = count;
    for (std::uint32_t k = 0; k < count; ++k) {
        for (std::uint32_t j = 0; j < points; ++j) {
            const float t = static_cast<float>(j) / static_cast<float>(points - 1);
            const Vec3 p = a + (b - a) * t;
            s.points.push_back({p.x, p.y, p.z, width});
        }
        s.colors.push_back({0.3f, 0.2f, 0.1f});
    }
    return s;
}

float column_density(const StrandRaster& r, std::uint32_t x) {
    float d = 0.0f;
    for (std::uint32_t y = 0; y < r.height; ++y) d += r.density[y * r.width + x];
    return d;
}

} // namespace

TEST_CASE("ADR-2315: a sub-pixel strand deposits its true width in every column it crosses") {
    const RasterCamera cam = camera_at(10.0f);
    const float width = 0.004f;
    const float px = strand_pixels(width, 10.0f, cam.focal_pixels);
    REQUIRE(px < 0.2f);
    StrandRaster r;
    r.clear(cam.width, cam.height);
    const RasterStats stats =
        raster_strands(strands_between({-3.0f, 0.03f, 0.0f}, {3.0f, 0.03f, 0.0f}, width, 1), cam, {}, r);
    CHECK(stats.segments == 8);
    CHECK(stats.fragments > 0);
    for (std::uint32_t x = 20; x < 44; ++x) CHECK(column_density(r, x) == doctest::Approx(-std::log1p(-px)).epsilon(0.05));
}

TEST_CASE("ADR-2315: dense strands add up to opaque hair while one alone stays faint") {
    const RasterCamera cam = camera_at(10.0f);
    const float width = 0.004f;
    StrandRaster one, many;
    one.clear(cam.width, cam.height);
    many.clear(cam.width, cam.height);
    // Exactly on a pixel row centre so all the coverage lands in one row.
    const float y = (0.5f - (31.5f / 64.0f)) * 2.0f * 10.0f / cam.focal_pixels * 32.0f;
    const Vec3 a{-1.0f, y, 0.0f}, b{1.0f, y, 0.0f};
    raster_strands(strands_between(a, b, width, 1), cam, {}, one);
    raster_strands(strands_between(a, b, width, 200), cam, {}, many);
    const float px = strand_pixels(width, 10.0f, cam.focal_pixels);
    CHECK(one.opacity(32, 31) == doctest::Approx(px).epsilon(0.1));
    CHECK(one.opacity(32, 31) < 0.2f);
    CHECK(many.opacity(32, 31) > 0.99f);
    CHECK(many.opacity(32, 31) == doctest::Approx(1.0f - std::exp(200.0f * std::log1p(-px))).epsilon(0.02));
    const Vec3 c = many.color(32, 31);
    CHECK(c.x > c.z); // the albedo's warmth survives the shading
}

TEST_CASE("ADR-2315: coverage is the strand's area whatever its direction on screen") {
    const RasterCamera cam = camera_at(10.0f, 128);
    const float width = 0.004f;
    StrandRaster flat, diagonal;
    flat.clear(cam.width, cam.height);
    diagonal.clear(cam.width, cam.height);
    const float l = 1.4f;
    raster_strands(strands_between({-l * 0.5f, 0.0f, 0.0f}, {l * 0.5f, 0.0f, 0.0f}, width, 1), cam, {}, flat);
    const float h = l * 0.5f / std::sqrt(2.0f);
    raster_strands(strands_between({-h, -h * 0.9f, 0.0f}, {h, h * 1.1f, 0.0f}, width, 1, 17), cam, {}, diagonal);
    float sf = 0.0f, sd = 0.0f;
    for (float d : flat.density) sf += d;
    for (float d : diagonal.density) sd += d;
    const float len_diag = std::sqrt((2 * h) * (2 * h) + (2 * h) * (2 * h));
    CHECK(sd / sf == doctest::Approx(len_diag / l).epsilon(0.05));
}

TEST_CASE("ADR-2315: the opaque depth hides strands behind it and draw order does not matter") {
    const RasterCamera cam = camera_at(10.0f);
    StrandBuffer s = strands_between({-1.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, 0.004f, 3);
    // A second, differently coloured strand further back.
    StrandBuffer t = strands_between({-1.0f, 0.0f, -2.0f}, {1.0f, 0.0f, -2.0f}, 0.004f, 3);
    for (auto& c : t.colors) c = {0.05f, 0.1f, 0.4f};
    StrandBuffer both = s, reversed = t;
    both.points.insert(both.points.end(), t.points.begin(), t.points.end());
    both.colors.insert(both.colors.end(), t.colors.begin(), t.colors.end());
    both.strands += t.strands;
    reversed.points.insert(reversed.points.end(), s.points.begin(), s.points.end());
    reversed.colors.insert(reversed.colors.end(), s.colors.begin(), s.colors.end());
    reversed.strands += s.strands;
    StrandRaster ra, rb;
    ra.clear(cam.width, cam.height);
    rb.clear(cam.width, cam.height);
    raster_strands(both, cam, {}, ra);
    raster_strands(reversed, cam, {}, rb);
    for (std::size_t i = 0; i < ra.density.size(); ++i) {
        CHECK(ra.density[i] == doctest::Approx(rb.density[i]).epsilon(1e-4));
        CHECK(ra.radiance[i].x == doctest::Approx(rb.radiance[i].x).epsilon(1e-4));
    }
    // An opaque wall between the two at z = -1 keeps only the near strand.
    const math::Vec4 wall = cam.view_proj * Vec4{0.0f, 0.0f, -1.0f, 1.0f};
    std::vector<float> depth(static_cast<std::size_t>(cam.width) * cam.height, wall.z / wall.w);
    StrandRaster occluded, near_only;
    occluded.clear(cam.width, cam.height);
    near_only.clear(cam.width, cam.height);
    raster_strands(both, cam, {}, occluded, depth);
    raster_strands(s, cam, {}, near_only);
    CHECK(occluded.coverage_sum() == doctest::Approx(near_only.coverage_sum()).epsilon(1e-4));
}

TEST_CASE("ADR-2315: strands behind the camera or off screen are culled") {
    const RasterCamera cam = camera_at(10.0f);
    StrandRaster r;
    r.clear(cam.width, cam.height);
    const RasterStats behind = raster_strands(strands_between({-1, 0, 12}, {1, 0, 12}, 0.004f, 1), cam, {}, r);
    CHECK(behind.segments == 0);
    CHECK(behind.culled == 8);
    const RasterStats off = raster_strands(strands_between({40, 0, 0}, {41, 0, 0}, 0.004f, 1), cam, {}, r);
    CHECK(off.segments == 0);
    CHECK(r.coverage_sum() == 0.0f);
    CHECK(strand_pixels(0.004f, 0.0f, cam.focal_pixels) > 1e9f);
}
