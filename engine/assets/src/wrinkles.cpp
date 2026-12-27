// SPDX-License-Identifier: Apache-2.0
// Expression wrinkle region weights (ADR-1381); see wrinkles.hpp.
#include "gamut/assets/wrinkles.hpp"

#include "gamut/assets/cooked.hpp"
#include "gamut/render/mesh.hpp"

#include <algorithm>
#include <cmath>

namespace gamut::assets {

std::optional<WrinkleSetup> wrinkle_setup(const ModelWrinkles& wrinkles, std::span<const render::MorphTarget> morphs) {
    if (!wrinkles.present() || wrinkles.regions.size() > kWrinkleSlots) return std::nullopt;
    for (const std::int32_t t : wrinkles.normal) if (t < 0) return std::nullopt;
    for (const std::int32_t t : wrinkles.color) if (t < 0) return std::nullopt;
    for (const std::int32_t t : wrinkles.mask) if (t < 0) return std::nullopt;
    WrinkleSetup s;
    bool driven = false;
    for (const ModelWrinkleRegion& r : wrinkles.regions) {
        if (r.map > 2 || r.mask > 3 || r.channel > 3) return std::nullopt;
        const std::size_t slot = std::size_t(r.mask) * 4 + r.channel;
        if (s.map[slot] >= 0) return std::nullopt; // two regions on one channel
        s.map[slot] = static_cast<std::int8_t>(r.map);
        for (const auto& [name, gain] : r.drivers) {
            if (!std::isfinite(gain) || gain == 0.0f) continue;
            for (std::size_t m = 0; m < morphs.size(); ++m)
                if (morphs[m].name == name) {
                    s.drivers[slot].emplace_back(static_cast<std::uint32_t>(m), gain);
                    driven = true;
                    break;
                }
        }
    }
    if (!driven) return std::nullopt;
    return s;
}

std::array<float, kWrinkleSlots> wrinkle_region_weights(const WrinkleSetup& setup, std::span<const float> morph_weights) noexcept {
    std::array<float, kWrinkleSlots> out{};
    for (std::size_t c = 0; c < kWrinkleSlots; ++c) {
        if (setup.map[c] < 0) continue;
        float w = 0.0f;
        for (const auto& [m, gain] : setup.drivers[c])
            if (m < morph_weights.size() && std::isfinite(morph_weights[m])) w += gain * std::max(0.0f, morph_weights[m]);
        out[c] = std::clamp(w, 0.0f, 1.0f);
    }
    return out;
}

std::array<math::Vec4, 4> wrinkle_shader_params(const WrinkleSetup& setup, std::span<const float> morph_weights) noexcept {
    const std::array<float, kWrinkleSlots> w = wrinkle_region_weights(setup, morph_weights);
    std::array<float, kWrinkleSlots> packed{};
    for (std::size_t c = 0; c < kWrinkleSlots; ++c)
        if (setup.map[c] >= 0 && w[c] > 1e-4f) packed[c] = 2.0f * float(setup.map[c]) + w[c];
    std::array<math::Vec4, 4> out;
    for (std::size_t t = 0; t < 4; ++t) out[t] = {packed[t * 4], packed[t * 4 + 1], packed[t * 4 + 2], packed[t * 4 + 3]};
    return out;
}

} // namespace gamut::assets
