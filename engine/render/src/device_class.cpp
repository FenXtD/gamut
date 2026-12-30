// SPDX-License-Identifier: Apache-2.0
#include "gamut/render/device_class.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <optional>
#include <string_view>

namespace gamut::render {
namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// The first run of digits at or after `from` (skipping spaces, "(tm)" and similar), if any.
std::optional<int> number_after(std::string_view s, std::size_t from) {
    std::size_t i = from;
    while (i < s.size() && !std::isdigit(static_cast<unsigned char>(s[i]))) {
        if (i - from > 8) return std::nullopt; // too far: the digits belong to something else
        ++i;
    }
    if (i >= s.size()) return std::nullopt;
    int n = 0;
    std::size_t digits = 0;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) && digits < 5) {
        n = n * 10 + (s[i] - '0');
        ++i;
        ++digits;
    }
    return n;
}

QualityTier lower_of(QualityTier a, QualityTier b) { return static_cast<int>(a) < static_cast<int>(b) ? a : b; }

// Mali: Midgard (T-series) and the small Bifrost/Valhall parts are entry level; G7x and G6xx are
// mid-range; G7xx/G9xx and Immortalis are flagship.
QualityTier mali_tier(std::string_view g, std::size_t at) {
    if (g.find("immortalis") != std::string_view::npos) return QualityTier::High;
    const std::size_t after = at + 5; // "mali-"
    if (after < g.size() && g[after] == 't') return QualityTier::Low;
    const auto n = number_after(g, after);
    if (!n) return QualityTier::Low;
    // Arm 5th-generation names (2025): Mali G1-Ultra and G1-Premium are flagship, G1-Pro mainstream
    // (arm.com/products/silicon-ip-multimedia). Without this they parse as "G1" and fall to Low.
    if (*n == 1 && after + 2 < g.size() && g[after + 2] == '-') {
        const std::string_view rest = g.substr(after + 3);
        if (rest.starts_with("ultra") || rest.starts_with("premium")) return QualityTier::High;
        if (rest.starts_with("pro")) return QualityTier::Medium;
    }
    if (*n < 100) return (*n >= 71 && *n <= 78) ? QualityTier::Medium : QualityTier::Low; // G71-G78 vs G31-G68
    const int series = *n / 100;
    if (series <= 3) return QualityTier::Low;  // G310
    if (series <= 6) return QualityTier::Medium; // G610, G615
    return QualityTier::High;                  // G710, G715, G720, G925
}

// Adreno: 5xx and the small 6xx are entry level; 620-649 and 710/720 mid-range; 650+ / 730+ / 8xx flagship.
QualityTier adreno_tier(int n) {
    if (n < 600) return QualityTier::Low;
    if (n < 700) return n < 620 ? QualityTier::Low : n < 650 ? QualityTier::Medium : QualityTier::High;
    if (n < 800) return n < 730 ? QualityTier::Medium : QualityTier::High;
    return QualityTier::High;
}


bool has(std::string_view g, std::string_view what) { return g.find(what) != std::string_view::npos; }

// Desktop parts (ADR-1526). Names come from the Vulkan driver, e.g. "Intel(R) UHD Graphics 620",
// "Mesa Intel(R) Iris(R) Xe Graphics (TGL GT2)", "AMD Radeon Graphics (RADV RENOIR)",
// "AMD Custom GPU 0405 (RADV VANGOGH)", "NVIDIA GeForce MX150", "NVIDIA GeForce GT 1030".
struct DesktopRating {
    QualityTier tier{QualityTier::High};
    bool rated{false}; // false: keep the project default
    std::string what;
};

// Intel: HD/UHD Graphics and GMA (Gen 9 to Gen 12 parts with 12 to 32 EUs) and the older Iris
// Plus/Pro are entry level; Iris Xe and the integrated Arc GPUs (Meteor Lake "Arc Graphics", Lunar
// Lake "Arc 140V") are mid-range. Discrete Arc (A/B-series numbers) is a desktop card.
std::optional<DesktopRating> intel_rating(std::string_view g, QualityTier fallback) {
    if (!has(g, "intel")) return std::nullopt;
    if (const auto a = g.find("arc"); a != std::string_view::npos) {
        std::size_t i = a + 3;
        while (i < g.size() && (g[i] == '(' || g[i] == 't' || g[i] == 'm' || g[i] == ')' || g[i] == ' ')) ++i;
        if (i + 1 < g.size() && (g[i] == 'a' || g[i] == 'b') && std::isdigit(static_cast<unsigned char>(g[i + 1])) != 0)
            return DesktopRating{fallback, false, "discrete GPU"};
        return DesktopRating{lower_of(fallback, QualityTier::Medium), true, "Intel Arc integrated GPU"};
    }
    if (has(g, "iris") && has(g, "xe")) return DesktopRating{lower_of(fallback, QualityTier::Medium), true, "Intel Iris Xe"};
    if (has(g, "hd graphics") || has(g, "uhd graphics") || has(g, "gma") || has(g, "iris"))
        return DesktopRating{QualityTier::Low, true, "older Intel integrated GPU"};
    return DesktopRating{lower_of(fallback, QualityTier::Medium), true, "Intel integrated GPU"};
}

// AMD APUs: Vega-based (Raven, Picasso, Renoir, Cezanne, Lucienne, Barcelo), Mendocino and the
// two-CU desktop Raphael/Granite Ridge GPUs are entry level; RDNA 2/3 APUs (Van Gogh in the Steam
// Deck, Rembrandt 660M/680M, Phoenix 740M-780M, Strix 880M/890M) are mid-range. Discrete
// entry-level Radeons (R5/R7, HD, RX 550/560 and older) are rated too.
std::optional<DesktopRating> amd_rating(std::string_view g, QualityTier fallback) {
    if (!has(g, "amd") && !has(g, "radeon") && !has(g, "radv")) return std::nullopt;
    static constexpr std::string_view kLowApus[] = {"raven", "picasso", "renoir", "cezanne", "lucienne", "barcelo",
                                                    "mendocino", "raphael", "granite", "stoney", "carrizo", "bristol"};
    static constexpr std::string_view kMidApus[] = {"vangogh", "custom gpu 0405", "custom gpu 0932", "rembrandt", "phoenix",
                                                    "hawk", "strix", "krackan", "gfx1103", "gfx1150"};
    for (const auto n : kMidApus)
        if (has(g, n)) return DesktopRating{lower_of(fallback, QualityTier::Medium), true, "AMD RDNA integrated GPU"};
    for (const auto n : kLowApus)
        if (has(g, n)) return DesktopRating{QualityTier::Low, true, "AMD Vega integrated GPU"};
    if (const auto v = g.find("vega "); v != std::string_view::npos)
        if (const auto n = number_after(g, v + 5); n && *n <= 11) return DesktopRating{QualityTier::Low, true, "AMD Vega integrated GPU"};
    // "Radeon 780M": the M-suffixed three-digit names are APUs.
    if (const auto r = g.find("radeon "); r != std::string_view::npos) {
        const auto n = number_after(g, r + 7);
        std::size_t e = r + 7;
        while (e < g.size() && std::isdigit(static_cast<unsigned char>(g[e])) == 0) ++e;
        while (e < g.size() && std::isdigit(static_cast<unsigned char>(g[e])) != 0) ++e;
        if (n && *n >= 600 && *n < 1000 && e < g.size() && g[e] == 'm')
            return DesktopRating{lower_of(fallback, QualityTier::Medium), true, "AMD RDNA integrated GPU"};
    }
    // "AMD Radeon(TM) Graphics" with no model is an APU the driver does not name further.
    if (has(g, "radeon(tm) graphics") || has(g, "radeon graphics"))
        return DesktopRating{QualityTier::Low, true, "AMD integrated GPU"};
    if (has(g, "radeon r5") || has(g, "radeon r7") || has(g, "radeon hd") || has(g, "rx 550") || has(g, "rx 560") ||
        has(g, "rx 460") || has(g, "rx 640") || has(g, "rx 6400") || has(g, "rx 6500"))
        return DesktopRating{lower_of(fallback, has(g, "rx 6") || has(g, "rx 5") || has(g, "rx 4") ? QualityTier::Medium : QualityTier::Low), true,
                             "entry-level Radeon"};
    return DesktopRating{fallback, false, "discrete GPU"};
}

// NVIDIA: GeForce MX1xx/2xx and GT cards are entry level, MX3xx-5xx and GTX 6xx-9xx and the
// GTX 1050/1650 class mid-range; anything newer keeps the project default.
std::optional<DesktopRating> nvidia_rating(std::string_view g, QualityTier fallback) {
    if (!has(g, "nvidia") && !has(g, "geforce") && !has(g, "quadro")) return std::nullopt;
    if (const auto m = g.find("geforce mx"); m != std::string_view::npos) {
        const auto n = number_after(g, m + 10);
        return DesktopRating{n && *n >= 300 ? lower_of(fallback, QualityTier::Medium) : QualityTier::Low, true, "GeForce MX"};
    }
    if (const auto t = g.find("geforce gt "); t != std::string_view::npos) return DesktopRating{QualityTier::Low, true, "GeForce GT"};
    if (const auto x = g.find("gtx "); x != std::string_view::npos) {
        if (const auto n = number_after(g, x + 4)) {
            if (*n < 1000 || *n == 1050 || *n == 1630 || *n == 1650)
                return DesktopRating{lower_of(fallback, QualityTier::Medium), true, std::format("GeForce GTX {}", *n)};
        }
    }
    return DesktopRating{fallback, false, "discrete GPU"};
}
} // namespace

DeviceClass classify_device(const DeviceProfile& device, QualityTier fallback) {
    DeviceClass out;
    out.tier = fallback;
    const std::string g = lower(device.gpu);
    std::string what = "unknown GPU";
    bool desktop_rated = false; // a desktop part with a rating of its own (ADR-1526)
    if (g.find("llvmpipe") != std::string::npos || g.find("lavapipe") != std::string::npos ||
        g.find("swiftshader") != std::string::npos || g.find("softpipe") != std::string::npos ||
        g.find("microsoft basic render") != std::string::npos) {
        out.family = GpuFamily::Software;
        out.tier = QualityTier::Low;
        what = "software rasterizer";
    } else if (g.find("immortalis") != std::string::npos && g.find("mali-") == std::string::npos) {
        // Mesa PanVK names the flagship parts "Immortalis-G720 MC12"; Arm's driver says "Mali-G720-Immortalis".
        out.family = GpuFamily::Mali;
        out.tier = QualityTier::High;
        what = "Immortalis";
    } else if (const auto m = g.find("mali-"); m != std::string::npos) {
        out.family = GpuFamily::Mali;
        out.tier = mali_tier(g, m);
        what = "Mali";
    } else if (const auto a = g.find("adreno"); a != std::string::npos) {
        out.family = GpuFamily::Adreno;
        const auto n = number_after(g, a + 6);
        out.tier = n ? adreno_tier(*n) : QualityTier::Low;
        what = n ? std::format("Adreno {}", *n) : "Adreno";
    } else if (g.find("powervr") != std::string::npos || g.find("img bxm") != std::string::npos ||
               g.find("img bxe") != std::string::npos) {
        out.family = GpuFamily::PowerVr;
        out.tier = QualityTier::Low; // the PowerVR parts shipping in phones today are entry level
        what = "PowerVR";
    } else if (g.find("xclipse") != std::string::npos) {
        out.family = GpuFamily::Xclipse;
        out.tier = QualityTier::High;
        what = "Xclipse";
    } else if (g.find("apple") != std::string::npos) {
        out.family = GpuFamily::Apple;
        out.tier = QualityTier::High;
        what = "Apple GPU";
    } else if (const auto intel = intel_rating(g, fallback)) {
        out.family = intel->rated ? GpuFamily::IntelIntegrated : GpuFamily::Desktop;
        out.tier = intel->tier;
        what = intel->what;
        desktop_rated = intel->rated;
    } else if (const auto amd = amd_rating(g, fallback)) {
        const bool apu = amd->what.find("integrated") != std::string::npos;
        out.family = apu ? GpuFamily::AmdIntegrated : GpuFamily::Desktop;
        out.tier = amd->tier;
        what = amd->what;
        desktop_rated = amd->rated;
    } else if (const auto nv = nvidia_rating(g, fallback)) {
        out.family = GpuFamily::Desktop;
        out.tier = nv->tier;
        what = nv->what;
        desktop_rated = nv->rated;
    }
    if (out.family == GpuFamily::Mali && g.find("mali-") != std::string::npos) {
        // "mali-g52 mc2" -> "Mali-G52"
        const auto m = g.find("mali-");
        std::size_t e = m + 5;
        while (e < g.size() && (std::isalnum(static_cast<unsigned char>(g[e])) != 0)) ++e;
        what = "Mali-" + lower(g.substr(m + 5, e - m - 5));
        for (std::size_t i = 5; i < what.size(); ++i) what[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(what[i])));
    }
    std::string why;
    switch (out.tier) {
    case QualityTier::Low: why = "entry-level"; break;
    case QualityTier::Medium: why = "mid-range"; break;
    case QualityTier::High: why = "high-end"; break;
    case QualityTier::Ultra: why = "high-end"; break;
    }
    out.reason = out.family == GpuFamily::Unknown || (out.family == GpuFamily::Desktop && !desktop_rated)
                     ? std::format("{}: project default", what)
                     : std::format("{}: {} GPU", what, why);
    // Memory: textures, lightmaps and shadow maps of a higher tier do not fit next to the OS.
    if (device.ram_mb > 0) {
        const QualityTier cap = device.mobile ? (device.ram_mb < 3072 ? QualityTier::Low : device.ram_mb < 5120 ? QualityTier::Medium : QualityTier::Ultra)
                                              : (device.ram_mb < 4096 ? QualityTier::Medium : QualityTier::Ultra);
        if (static_cast<int>(cap) < static_cast<int>(out.tier)) {
            out.tier = cap;
            out.reason += std::format(", capped by {} MB RAM", device.ram_mb);
        }
    }
    // A dual-core desktop (logical cores) cannot feed a High frame's shadow cascades, culling and
    // simulation at once (ADR-1526). Phones are rated by their GPU family instead.
    if (!device.mobile && device.cpu_cores > 0 && device.cpu_cores <= 2 && static_cast<int>(out.tier) > static_cast<int>(QualityTier::Medium)) {
        out.tier = QualityTier::Medium;
        out.reason += std::format(", capped by {} CPU cores", device.cpu_cores);
    }
    if (!device.compute && static_cast<int>(out.tier) > static_cast<int>(QualityTier::Medium)) {
        out.tier = QualityTier::Medium;
        out.reason += ", capped (no compute shaders)";
    }
    return out;
}

std::uint32_t device_msaa_samples(const DeviceProfile& device, QualityTier tier, std::uint32_t samples) {
    if (device.mobile || samples <= 2) return samples;
    const GpuFamily family = classify_device(device, tier).family;
    return family == GpuFamily::IntelIntegrated || family == GpuFamily::AmdIntegrated ? 2u : samples;
}

ResidencyPolicy residency_policy(const DeviceProfile& device, QualityTier tier) {
    ResidencyPolicy out;
    if (!device.mobile) {
        // ADR-1527: Intel and AMD integrated GPUs have no video memory of their own; textures come
        // out of the same system RAM as the game and the OS, so they get a budget like a phone's.
        const GpuFamily family = classify_device(device, tier).family;
        if (family != GpuFamily::IntelIntegrated && family != GpuFamily::AmdIntegrated) {
            out.reason = "desktop: no asset budget";
            return out;
        }
        std::uint32_t mb = device.ram_mb > 0 ? std::clamp<std::uint32_t>(device.ram_mb / 4u, 512u, 3072u) : 1024u;
        if (tier == QualityTier::Low) mb = mb * 3u / 4u;
        mb = mb / 64u * 64u;
        out.budget_mb = mb;
        out.mip_streaming = true;
        out.reason = device.ram_mb > 0
                         ? std::format("integrated GPU with {} MB shared RAM: {} MB asset budget, texture streaming on", device.ram_mb, mb)
                         : std::format("integrated GPU, RAM unknown: {} MB asset budget, texture streaming on", mb);
        return out;
    }
    std::uint32_t mb = device.ram_mb > 0 ? std::clamp<std::uint32_t>(device.ram_mb / 6u, 256u, 1536u) : 512u;
    if (tier == QualityTier::Low) mb = mb * 3u / 4u;
    mb = std::max<std::uint32_t>(mb / 64u * 64u, 192u);
    out.budget_mb = mb;
    out.mip_streaming = true;
    out.reason = device.ram_mb > 0 ? std::format("phone with {} MB RAM: {} MB asset budget, texture streaming on", device.ram_mb, mb)
                                   : std::format("phone, RAM unknown: {} MB asset budget, texture streaming on", mb);
    return out;
}

} // namespace gamut::render
