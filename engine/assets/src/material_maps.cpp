// SPDX-License-Identifier: Apache-2.0
// Material maps from model files (FBX, OBJ): bump (height) maps turned into tangent-space normal
// maps (ADR-1547) and separate roughness and metalness maps packed into one (ADR-1548).
#include "gamut/assets/importers.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace gamut::assets {

namespace {

struct ColourCounts {
    std::size_t samples{0}, coloured{0}, bluish{0};
};

ColourCounts count_colours(const render::Image& image) noexcept {
    ColourCounts c;
    const std::size_t count = static_cast<std::size_t>(image.width) * image.height;
    if (count == 0 || image.pixels.size() < count * 4) return c;
    // Sample up to 64k pixels evenly. Normal maps are bluish (b well above 128 and above r and g
    // on average); height maps are grey (r = g = b) or a single channel.
    const std::size_t step = std::max<std::size_t>(1, count / 65536);
    for (std::size_t i = 0; i < count; i += step) {
        const std::uint8_t* p = &image.pixels[i * 4];
        const int r = p[0], g = p[1], b = p[2];
        ++c.samples;
        if (std::abs(r - g) > 6 || std::abs(g - b) > 6 || std::abs(r - b) > 6) ++c.coloured;
        if (b >= 160 && b >= r && b >= g) ++c.bluish;
    }
    return c;
}

} // namespace

bool looks_like_normal_map(const render::Image& image) noexcept {
    const ColourCounts c = count_colours(image);
    return c.samples > 0 && c.coloured * 2 > c.samples && c.bluish * 10 >= c.samples * 7;
}

bool looks_like_height_map(const render::Image& image) noexcept {
    const ColourCounts c = count_colours(image);
    return c.samples > 0 && c.coloured * 10 < c.samples;
}

render::Image height_to_normal_map(const render::Image& height, float strength) {
    render::Image out;
    out.width = height.width;
    out.height = height.height;
    const std::uint32_t w = height.width, h = height.height;
    if (w == 0 || h == 0 || height.pixels.size() < static_cast<std::size_t>(w) * h * 4) return out;
    std::vector<float> lum(static_cast<std::size_t>(w) * h);
    for (std::size_t i = 0; i < lum.size(); ++i) {
        const std::uint8_t* p = &height.pixels[i * 4];
        lum[i] = (0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2]) / 255.0f;
    }
    if (!std::isfinite(strength)) strength = 1.0f;
    const float k = strength * static_cast<float>(std::max(w, h)) / 64.0f;
    const auto at = [&](std::int64_t x, std::int64_t y) {
        x = ((x % w) + w) % w;
        y = ((y % h) + h) % h;
        return lum[static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)];
    };
    out.pixels.resize(lum.size() * 4);
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::int64_t X = x, Y = y;
            // Sobel, divided by 8 so a ramp of one unit per pixel gives a gradient of 1.
            const float dx = ((at(X + 1, Y - 1) + 2 * at(X + 1, Y) + at(X + 1, Y + 1)) - (at(X - 1, Y - 1) + 2 * at(X - 1, Y) + at(X - 1, Y + 1))) / 8.0f;
            const float dy = ((at(X - 1, Y + 1) + 2 * at(X, Y + 1) + at(X + 1, Y + 1)) - (at(X - 1, Y - 1) + 2 * at(X, Y - 1) + at(X + 1, Y - 1))) / 8.0f;
            // Image rows run down, tangent-space +Y (green) runs up the image.
            float nx = -dx * k, ny = dy * k, nz = 1.0f;
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            nx /= len;
            ny /= len;
            nz /= len;
            std::uint8_t* o = &out.pixels[(static_cast<std::size_t>(y) * w + x) * 4];
            const auto enc = [](float v) { return static_cast<std::uint8_t>(std::lround(std::clamp(v * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f)); };
            o[0] = enc(nx);
            o[1] = enc(ny);
            o[2] = enc(nz);
            o[3] = 255;
        }
    return out;
}

render::Image pack_metallic_roughness(const render::Image* roughness, const render::Image* metalness, bool glossiness) {
    const auto usable = [](const render::Image* i) {
        return i && i->width > 0 && i->height > 0 && i->pixels.size() >= static_cast<std::size_t>(i->width) * i->height * 4;
    };
    if (!usable(roughness)) roughness = nullptr;
    if (!usable(metalness)) metalness = nullptr;
    render::Image out;
    out.width = std::max(roughness ? roughness->width : 1u, metalness ? metalness->width : 1u);
    out.height = std::max(roughness ? roughness->height : 1u, metalness ? metalness->height : 1u);
    out.pixels.assign(static_cast<std::size_t>(out.width) * out.height * 4, 255);
    const auto sample = [&](const render::Image& img, std::uint32_t x, std::uint32_t y) {
        const std::uint32_t sx = static_cast<std::uint32_t>(static_cast<std::uint64_t>(x) * img.width / out.width);
        const std::uint32_t sy = static_cast<std::uint32_t>(static_cast<std::uint64_t>(y) * img.height / out.height);
        const std::uint8_t* p = &img.pixels[(static_cast<std::size_t>(sy) * img.width + sx) * 4];
        return static_cast<std::uint8_t>(std::lround(0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2]));
    };
    for (std::uint32_t y = 0; y < out.height; ++y)
        for (std::uint32_t x = 0; x < out.width; ++x) {
            std::uint8_t* o = &out.pixels[(static_cast<std::size_t>(y) * out.width + x) * 4];
            if (roughness) {
                const std::uint8_t r = sample(*roughness, x, y);
                o[1] = glossiness ? static_cast<std::uint8_t>(255 - r) : r;
            }
            if (metalness) o[2] = sample(*metalness, x, y);
        }
    return out;
}

} // namespace gamut::assets

