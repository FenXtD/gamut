// SPDX-License-Identifier: Apache-2.0
#include "gamut/assets/importers.hpp"
#include "gamut/render/virtual_geometry.hpp"
#include "gamut/assets/correctives.hpp"
#include "gamut/assets/pose_network.hpp"
#include "gamut/assets/import_cancel.hpp"
#include "gamut/assets/ies.hpp"
#include "gamut/assets/skeleton.hpp"
#include "gamut/render/environment_map.hpp"

#include "cgltf.h"
#include "meshoptimizer.h"
#include "draco/compression/decode.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <tuple>
#include <set>
#include <utility>

namespace gamut::assets {

// ---- settings ----------------------------------------------------------------------------------

json::Value TextureImportSettings::to_json() const {
    json::Value v = json::Value::object();
    v.set("srgb", srgb);
    v.set("mipmaps", mipmaps);
    v.set("max_size", max_size);
    v.set("flip_y", flip_y);
    v.set("filter", nearest ? "nearest" : "linear");
    if (compression != "none") v.set("compression", compression);
    if (compression_thorough) v.set("compression_thorough", true);
    if (alpha_coverage_cutoff > 0.0f) v.set("alpha_coverage_cutoff", alpha_coverage_cutoff);
    return v;
}

TextureImportSettings TextureImportSettings::from_json(const json::Value& v) {
    TextureImportSettings s;
    s.srgb = v["srgb"].as_bool(s.srgb);
    s.mipmaps = v["mipmaps"].as_bool(s.mipmaps);
    s.max_size = static_cast<std::uint32_t>(std::clamp<std::int64_t>(v["max_size"].as_int(s.max_size), 1, 16384));
    s.flip_y = v["flip_y"].as_bool(s.flip_y);
    s.nearest = v["filter"].as_string() == "nearest";
    if (v["compression"].is_string()) s.compression = v["compression"].as_string();
    s.compression_thorough = v["compression_thorough"].as_bool(false);
    s.alpha_coverage_cutoff = v["alpha_coverage_cutoff"].as_float(0.0f);
    if (!(s.alpha_coverage_cutoff > 0.0f && s.alpha_coverage_cutoff < 1.0f)) s.alpha_coverage_cutoff = 0.0f;
    return s;
}

json::Value CorrectiveSettings::to_json() const {
    json::Value v = json::Value::object();
    v.set("joint", joint);
    json::Value a = json::Value::array();
    a.push(axis.x);
    a.push(axis.y);
    a.push(axis.z);
    v.set("axis", std::move(a));
    v.set("degrees", degrees);
    if (start_degrees != 0.0f) v.set("start_degrees", start_degrees);
    if (!morph.empty()) v.set("morph", morph);
    else if (target != "dual_quaternion") v.set("target", target);
    if (skin != 0) v.set("skin", static_cast<std::int64_t>(skin));
    if (morph.empty() && steps != CorrectiveSettings{}.steps) v.set("steps", static_cast<std::int64_t>(steps));
    return v;
}

Result<CorrectiveSettings> CorrectiveSettings::from_json(const json::Value& v) {
    if (!v.is_object()) return make_error(ErrorCode::InvalidArgument, "corrective is not an object");
    CorrectiveSettings c;
    c.joint = v["joint"].as_string_or("");
    if (c.joint.empty() || c.joint.size() > 256) return make_error(ErrorCode::InvalidArgument, "corrective without a joint");
    if (const json::Value* a = v.find("axis")) {
        if (!a->is_array() || a->as_array().size() != 3 || !(*a)[0].is_number() || !(*a)[1].is_number() || !(*a)[2].is_number())
            return make_error(ErrorCode::InvalidArgument, std::format("corrective '{}': axis must be [x, y, z]", c.joint));
        c.axis = {(*a)[0].as_float(), (*a)[1].as_float(), (*a)[2].as_float()};
    }
    c.degrees = v["degrees"].as_float(c.degrees);
    c.start_degrees = v["start_degrees"].as_float(c.start_degrees);
    c.morph = v["morph"].as_string_or("");
    c.target = v["target"].as_string_or(c.target);
    c.skin = static_cast<std::uint32_t>(std::clamp<std::int64_t>(v["skin"].as_int(0), 0, 65535));
    c.steps = static_cast<std::uint32_t>(std::clamp<std::int64_t>(v["steps"].as_int(c.steps), 1, 8));
    if (!std::isfinite(c.axis.x + c.axis.y + c.axis.z + c.degrees + c.start_degrees))
        return make_error(ErrorCode::InvalidArgument, std::format("corrective '{}': non-finite values", c.joint));
    return c;
}

json::Value ModelImportSettings::to_json() const {
    json::Value v = json::Value::object();
    v.set("scale", scale);
    v.set("generate_tangents", generate_tangents);
    v.set("import_textures", import_textures);
    v.set("max_texture_size", max_texture_size);
    if (texture_compression != "none") v.set("texture_compression", texture_compression);
    if (rgba8_max_size != 0) v.set("rgba8_max_size", static_cast<std::int64_t>(rgba8_max_size));
    // Written only when changed, so existing .meta files stay as they are.
    if (!optimize_meshes) v.set("optimize_meshes", false);
    if (lods != ModelImportSettings{}.lods) v.set("lods", lods);
    if (lod_error != ModelImportSettings{}.lod_error) v.set("lod_error", lod_error);
    if (virtual_geometry) v.set("virtual_geometry", true);
    if (virtual_geometry_min_triangles != ModelImportSettings{}.virtual_geometry_min_triangles)
        v.set("virtual_geometry_min_triangles", static_cast<std::int64_t>(virtual_geometry_min_triangles));
    if (!import_lights) v.set("import_lights", false);
    if (blend_as != "blend") v.set("blend_as", blend_as);
    if (!import_cameras) v.set("import_cameras", false);
    if (light_intensity_scale != ModelImportSettings{}.light_intensity_scale) v.set("light_intensity_scale", light_intensity_scale);
    if (!keyframe_reduction) v.set("keyframe_reduction", false);
    if (keyframe_rotation_error != ModelImportSettings{}.keyframe_rotation_error) v.set("keyframe_rotation_error", keyframe_rotation_error);
    if (keyframe_error != ModelImportSettings{}.keyframe_error) v.set("keyframe_error", keyframe_error);
    if (!skeleton_migrations.empty()) {
        json::Value a = json::Value::array();
        for (const std::string& m : skeleton_migrations) a.as_array().emplace_back(m);
        v.set("skeleton_migrations", std::move(a));
    }
    if (!correctives.empty()) {
        json::Value a = json::Value::array();
        for (const CorrectiveSettings& c : correctives) a.push(c.to_json());
        v.set("correctives", std::move(a));
    }
    if (!clips.empty()) {
        json::Value a = json::Value::array();
        for (const ClipImportSettings& c : clips) a.push(c.to_json());
        v.set("clips", std::move(a));
    }
    return v;
}

ModelImportSettings ModelImportSettings::from_json(const json::Value& v) {
    ModelImportSettings s;
    s.scale = v["scale"].as_float(s.scale);
    if (!(s.scale > 0.0f)) s.scale = 1.0f;
    s.generate_tangents = v["generate_tangents"].as_bool(s.generate_tangents);
    s.import_textures = v["import_textures"].as_bool(s.import_textures);
    s.max_texture_size =
        static_cast<std::uint32_t>(std::clamp<std::int64_t>(v["max_texture_size"].as_int(s.max_texture_size), 1, 16384));
    if (v["texture_compression"].is_string()) s.texture_compression = v["texture_compression"].as_string();
    s.rgba8_max_size = static_cast<std::uint32_t>(std::clamp<std::int64_t>(v["rgba8_max_size"].as_int(0), 0, 16384));
    s.optimize_meshes = v["optimize_meshes"].as_bool(s.optimize_meshes);
    s.lods = static_cast<std::uint32_t>(
        std::clamp<std::int64_t>(v["lods"].as_int(s.lods), 0, static_cast<std::int64_t>(render::kMaxMeshLods) - 1));
    s.lod_error = v["lod_error"].as_float(s.lod_error);
    if (!(s.lod_error > 0.0f)) s.lod_error = 0.05f;
    s.lod_error = std::min(s.lod_error, 1.0f);
    s.virtual_geometry = v["virtual_geometry"].as_bool(s.virtual_geometry);
    s.virtual_geometry_min_triangles = static_cast<std::uint32_t>(std::clamp<std::int64_t>(
        v["virtual_geometry_min_triangles"].as_int(s.virtual_geometry_min_triangles), 0, std::int64_t{1} << 30));
    s.import_lights = v["import_lights"].as_bool(s.import_lights);
    s.blend_as = v["blend_as"].as_string_or(s.blend_as);
    if (s.blend_as != "blend" && s.blend_as != "alpha_test") s.blend_as = "blend";
    s.import_cameras = v["import_cameras"].as_bool(s.import_cameras);
    s.light_intensity_scale = v["light_intensity_scale"].as_float(s.light_intensity_scale);
    if (!(s.light_intensity_scale >= 0.0f) || !std::isfinite(s.light_intensity_scale)) s.light_intensity_scale = 1.0f / 683.0f;
    s.keyframe_reduction = v["keyframe_reduction"].as_bool(s.keyframe_reduction);
    s.keyframe_rotation_error = std::clamp(v["keyframe_rotation_error"].as_float(s.keyframe_rotation_error), 0.0f, 10.0f);
    if (!std::isfinite(s.keyframe_rotation_error)) s.keyframe_rotation_error = ModelImportSettings{}.keyframe_rotation_error;
    s.keyframe_error = std::clamp(v["keyframe_error"].as_float(s.keyframe_error), 0.0f, 0.1f);
    if (!std::isfinite(s.keyframe_error)) s.keyframe_error = ModelImportSettings{}.keyframe_error;
    if (v["skeleton_migrations"].is_array())
        for (const json::Value& m : v["skeleton_migrations"].as_array())
            if (m.is_string() && !m.as_string().empty() && s.skeleton_migrations.size() < 64) s.skeleton_migrations.push_back(m.as_string());
    // Malformed entries are dropped here (settings parsing never fails); add_corrective reports
    // the rest at import.
    if (v["correctives"].is_array())
        for (const json::Value& c : v["correctives"].as_array())
            if (auto parsed = CorrectiveSettings::from_json(c); parsed && s.correctives.size() < render::kMaxMorphTargets)
                s.correctives.push_back(std::move(*parsed));
    if (v["clips"].is_array())
        for (const json::Value& c : v["clips"].as_array())
            if (auto parsed = ClipImportSettings::from_json(c); parsed && s.clips.size() < 1024) s.clips.push_back(std::move(*parsed));
    return s;
}

// ---- textures ----------------------------------------------------------------------------------

std::vector<std::string> skin_weight_warnings(std::string_view mesh, const render::SkinWeightStats& s) {
    std::vector<std::string> out;
    if (s.unweighted)
        out.push_back(std::format("{}: {} of {} skinned vertices have no joint weights and are bound to the first joint", mesh,
                                  s.unweighted, s.vertices));
    if (s.over_limit)
        out.push_back(std::format("{}: {} vertices have more than 4 joint influences; the weakest were dropped and the rest "
                                  "renormalized (largest dropped weight {:.3f}; limit influences in the source tool)",
                                  mesh, s.over_limit, s.max_dropped_weight));
    if (s.duplicate_joints)
        out.push_back(std::format("{}: {} vertices list the same joint more than once; their weights were merged", mesh,
                                  s.duplicate_joints));
    return out;
}

CookedTexture cook_texture(const render::Image& image, std::string name, bool srgb, bool mipmaps, std::uint32_t max_size,
                           float alpha_coverage_cutoff) {
    CookedTexture t;
    t.name = std::move(name);
    t.srgb = srgb;
    const bool oversized = image.width > max_size || image.height > max_size;
    if (mipmaps || oversized) {
        t.mips = render::build_mip_chain(image, srgb);
        // Coverage is matched to the full-resolution source, before oversized levels are dropped.
        if (mipmaps) render::preserve_alpha_coverage(t.mips, alpha_coverage_cutoff);
        std::size_t drop = 0;
        while (drop + 1 < t.mips.size() && (t.mips[drop].width > max_size || t.mips[drop].height > max_size)) ++drop;
        t.mips.erase(t.mips.begin(), t.mips.begin() + static_cast<std::ptrdiff_t>(drop));
        if (!mipmaps) t.mips.resize(1);
    } else {
        t.mips.push_back(image);
    }
    return t;
}

CookedTexture cook_hdr_texture(const render::ImageF& source, std::string name, std::uint32_t max_size) {
    const std::uint32_t limit = std::clamp(max_size, 4u, 8192u);
    const render::ImageF image = render::downsample_to_fit(source, limit, std::max(2u, limit / 2));
    CookedTexture t;
    t.name = std::move(name);
    t.srgb = true;
    t.hdr = true;
    t.hdr_width = image.width;
    t.hdr_height = image.height;
    t.hdr_pixels.resize(image.pixels.size());
    for (std::size_t i = 0; i < image.pixels.size(); ++i) t.hdr_pixels[i] = render::float_to_half(image.pixels[i]);
    const auto sh = render::SphericalHarmonics9::project(image);
    t.sh = sh.coefficients;
    // LDR preview (Reinhard, sRGB) at most 1024 wide.
    const render::ImageF small = render::downsample_to_fit(image, 1024, 512);
    render::Image ldr;
    ldr.width = small.width;
    ldr.height = small.height;
    ldr.pixels.resize(std::size_t{small.width} * small.height * 4);
    for (std::size_t i = 0; i < std::size_t{small.width} * small.height; ++i) {
        for (int c = 0; c < 3; ++c) {
            const float v = small.pixels[i * 4 + c];
            const float m = v / (1.0f + v);
            const float e = m <= 0.0031308f ? m * 12.92f : 1.055f * std::pow(m, 1.0f / 2.4f) - 0.055f;
            ldr.pixels[i * 4 + c] = static_cast<std::uint8_t>(std::lround(std::clamp(e, 0.0f, 1.0f) * 255.0f));
        }
        ldr.pixels[i * 4 + 3] = 255;
    }
    t.mips = render::build_mip_chain(ldr, true);
    return t;
}

void strip_rgba8_levels(CookedTexture& texture, std::uint32_t max_size) {
    if (max_size == 0 || texture.hdr || texture.mips.empty()) return;
    const bool covered = std::any_of(texture.compressed.begin(), texture.compressed.end(),
                                     [&](const CompressedMips& v) { return v.levels.size() == texture.mips.size(); });
    if (!covered) return;
    for (auto& m : texture.mips) {
        if (std::max(m.width, m.height) <= max_size) continue;
        m.pixels.clear();
        m.pixels.shrink_to_fit();
    }
}

Result<void> compress_cooked_texture(CookedTexture& texture, std::string_view setting, CompressionEffort effort) {
    auto codecs = parse_compression_setting(setting);
    if (!codecs) return std::move(codecs).error();
    texture.compressed.clear();
    if (texture.hdr || texture.mips.empty()) return {};
    for (const auto codec : *codecs) {
        auto mips = compress_mips(texture.mips, codec, texture.srgb, effort);
        if (!mips) return std::move(mips).error();
        texture.compressed.push_back(std::move(*mips));
    }
    return {};
}

namespace {

// Basis codec a cooked variant can be transcoded to, when the file's blocks map onto it without a
// lossy re-encode in the transcoder (4x4 Basis data for BC and ASTC 4x4, 6x6 for ASTC 6x6).
std::optional<render::Ktx2Target> ktx2_target(TextureCodec codec, const render::Ktx2Info& info) {
    const bool b4 = info.block_width == 4 && info.block_height == 4;
    switch (codec) {
        case TextureCodec::BC1: return b4 ? std::optional(render::Ktx2Target::BC1) : std::nullopt;
        case TextureCodec::BC3: return b4 ? std::optional(render::Ktx2Target::BC3) : std::nullopt;
        case TextureCodec::BC7: return b4 ? std::optional(render::Ktx2Target::BC7) : std::nullopt;
        case TextureCodec::ASTC4x4: return b4 ? std::optional(render::Ktx2Target::ASTC4x4) : std::nullopt;
        case TextureCodec::ASTC6x6:
            return info.block_width == 6 && info.block_height == 6 ? std::optional(render::Ktx2Target::ASTC6x6) : std::nullopt;
    }
    return std::nullopt;
}

} // namespace

std::optional<Result<CookedTexture>> cook_ktx2_texture(std::span<const std::uint8_t> bytes, std::string name, bool srgb,
                                                       bool mipmaps, std::uint32_t max_size, float alpha_coverage_cutoff,
                                                       std::string_view compression, CompressionEffort effort) {
    // Coverage-preserving alpha rewrites the mips, so those textures take the generic path.
    if (!render::is_ktx2_image(bytes) || alpha_coverage_cutoff > 0.0f) return std::nullopt;
    auto info = render::ktx2_info(bytes);
    if (!info || info->hdr) return std::nullopt;
    auto codecs = parse_compression_setting(compression);
    if (!codecs) return Result<CookedTexture>(std::move(codecs).error());
    // The levels cook_texture would keep: the first one within max_size, then (with mipmaps) the
    // rest of the chain down to 1x1.
    const auto side = [&](std::uint32_t level) { return std::max(std::max(1u, info->width >> level), std::max(1u, info->height >> level)); };
    std::uint32_t chain = 1;
    while (side(chain - 1) > 1) ++chain;
    std::uint32_t first = 0;
    while (first + 1 < chain && side(first) > max_size) ++first;
    if (first >= info->levels) return std::nullopt; // the file does not store the level to start from
    const std::uint32_t end = mipmaps ? chain : first + 1;
    const std::uint32_t stored = std::min(end, info->levels) - first;

    auto rgba = render::transcode_ktx2_levels(bytes, first, stored, render::Ktx2Target::RGBA8);
    if (!rgba) return Result<CookedTexture>(std::move(rgba).error());
    CookedTexture t;
    t.name = std::move(name);
    t.srgb = srgb;
    for (std::uint32_t i = 0; i < stored; ++i) {
        render::Image m;
        m.width = std::max(1u, info->width >> (first + i));
        m.height = std::max(1u, info->height >> (first + i));
        m.pixels = std::move((*rgba)[i]);
        t.mips.push_back(std::move(m));
    }
    if (first + stored < end) {
        // Levels the file does not store are box-filtered from its smallest one, as for PNG.
        auto rest = render::build_mip_chain(t.mips.back(), srgb);
        for (std::size_t i = 1; i < rest.size() && t.mips.size() < end - first; ++i) t.mips.push_back(std::move(rest[i]));
    }
    bool opaque = true;
    for (std::size_t i = 3; i < t.mips[0].pixels.size() && opaque; i += 4) opaque = t.mips[0].pixels[i] == 255;
    for (TextureCodec codec : *codecs) {
        if (codec == TextureCodec::BC1 && !opaque) codec = TextureCodec::BC3; // as compress_mips promotes it
        CompressedMips variant;
        variant.codec = codec;
        if (const auto target = ktx2_target(codec, *info)) {
            if (auto direct = render::transcode_ktx2_levels(bytes, first, stored, *target)) variant.levels = std::move(*direct);
        }
        // Levels not transcoded (the transcoder lacks the target, or the file stops early) are encoded.
        const std::span<const render::Image> remaining = std::span(t.mips).subspan(variant.levels.size());
        if (!remaining.empty()) {
            auto encoded = compress_mips(remaining, codec, srgb, effort);
            if (!encoded) return Result<CookedTexture>(std::move(encoded).error());
            for (auto& level : encoded->levels) variant.levels.push_back(std::move(level));
        }
        t.compressed.push_back(std::move(variant));
    }
    return Result<CookedTexture>(std::move(t));
}

Result<CookedTexture> import_texture(const fs::Path& path, const TextureImportSettings& settings) {
    if (auto codecs = parse_compression_setting(settings.compression); !codecs)
        return make_error(ErrorCode::InvalidArgument, std::format("{}: {}", path.string(), codecs.error().message));
    {
        auto bytes = fs::read_binary(path);
        if (!bytes) return std::move(bytes).error();
        std::string ext = path.extension().string();
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (ext == ".ies") {
            // Photometric profile (ADR-0235): baked to a sRGB lat-long light cookie, uncompressed
            // (block compression would band the smooth falloff) and without mips (the cookie
            // atlas samples one 256 x 256 level).
            auto ies = parse_ies(std::string_view(reinterpret_cast<const char*>(bytes->data()), bytes->size()));
            if (!ies) return make_error(ErrorCode::ParseError, std::format("{}: {}", path.string(), ies.error().message));
            return cook_texture(ies_cookie_image(*ies), path.filename().string(), true, false, 256);
        }
        if (render::is_hdr_image(*bytes)) {
            auto hdr = render::decode_image_hdr(*bytes);
            if (!hdr) return make_error(ErrorCode::ParseError, std::format("{}: {}", path.string(), hdr.error().message));
            if (settings.flip_y) {
                const std::size_t row = std::size_t{hdr->width} * 4;
                for (std::uint32_t y = 0; y < hdr->height / 2; ++y)
                    std::swap_ranges(hdr->pixels.begin() + static_cast<std::ptrdiff_t>(y * row),
                                     hdr->pixels.begin() + static_cast<std::ptrdiff_t>((y + 1) * row),
                                     hdr->pixels.begin() + static_cast<std::ptrdiff_t>((hdr->height - 1 - y) * row));
            }
            return cook_hdr_texture(*hdr, path.filename().string(), settings.max_size);
        }
        // Basis Universal KTX2 (ADR-0805): its own mips, block variants transcoded directly.
        if (!settings.flip_y) {
            if (auto cooked = cook_ktx2_texture(*bytes, path.filename().string(), settings.srgb, settings.mipmaps, settings.max_size,
                                                settings.alpha_coverage_cutoff, settings.compression,
                                                settings.compression_thorough ? CompressionEffort::Thorough : CompressionEffort::Fast)) {
                if (!*cooked) return make_error(cooked->error().code, std::format("{}: {}", path.string(), cooked->error().message));
                return std::move(**cooked);
            }
        }
    }
    if (import_cancel_requested()) return import_cancelled_error(); // ADR-1143
    auto img = render::load_image(path);
    if (!img) return std::move(img).error();
    if (import_cancel_requested()) return import_cancelled_error();
    render::Image& image = *img;
    if (settings.flip_y) {
        const std::size_t row = std::size_t{image.width} * 4;
        for (std::uint32_t y = 0; y < image.height / 2; ++y)
            std::swap_ranges(image.pixels.begin() + static_cast<std::ptrdiff_t>(y * row),
                             image.pixels.begin() + static_cast<std::ptrdiff_t>((y + 1) * row),
                             image.pixels.begin() + static_cast<std::ptrdiff_t>((image.height - 1 - y) * row));
    }
    CookedTexture t = cook_texture(image, path.filename().string(), settings.srgb, settings.mipmaps, settings.max_size,
                                   settings.alpha_coverage_cutoff);
    if (auto r = compress_cooked_texture(t, settings.compression,
                                         settings.compression_thorough ? CompressionEffort::Thorough : CompressionEffort::Fast);
        !r) {
        if (r.error().code == ErrorCode::Cancelled) return std::move(r).error();
        return make_error(r.error().code, std::format("{}: {}", path.string(), r.error().message));
    }
    return t;
}

// ---- glTF ----------------------------------------------------------------------------------------

math::Vec2 gltf_texture_transform_uv(math::Vec2 uv, math::Vec2 offset, float rotation, math::Vec2 scale) {
    const float x = uv.x * scale.x, y = uv.y * scale.y;
    const float c = std::cos(rotation), s = std::sin(rotation);
    return {offset.x + c * x + s * y, offset.y - s * x + c * y};
}

namespace {

math::Vec2 apply_texture_transform(const cgltf_texture_transform& xf, math::Vec2 uv) {
    return gltf_texture_transform_uv(uv, {xf.offset[0], xf.offset[1]}, xf.rotation, {xf.scale[0], xf.scale[1]});
}

// Builds a path from UTF-8 bytes without relying on the narrow (ANSI on Windows) code page.
fs::Path utf8_path(std::string_view bytes) {
    std::u8string u;
    u.reserve(bytes.size());
    for (const char c : bytes) u.push_back(static_cast<char8_t>(c));
    return fs::Path(u);
}

struct ReadContext {
    fs::Path sandbox;
    std::vector<fs::Path>* dependencies;
    std::string error;
    bool memory_only{false}; // import_gltf_memory: every external reference fails
};

bool inside(const fs::Path& root, const fs::Path& p) {
    std::error_code ec;
    const fs::Path r = std::filesystem::weakly_canonical(root, ec);
    if (ec) return false;
    const fs::Path c = std::filesystem::weakly_canonical(p, ec);
    if (ec) return false;
    auto ri = r.begin();
    auto ci = c.begin();
    for (; ri != r.end(); ++ri, ++ci) {
        if (ci == c.end() || *ri != *ci) return false;
    }
    return true;
}

cgltf_result sandboxed_read(const cgltf_memory_options*, const cgltf_file_options* options, const char* path,
                            cgltf_size* size, void** data) {
    auto* ctx = static_cast<ReadContext*>(options->user_data);
    const std::string_view sv(path);
    if (ctx->memory_only) {
        ctx->error = std::format("external reference in an in-memory glTF: {}", sv);
        return cgltf_result_file_not_found;
    }
    if (sv.find("://") != std::string_view::npos) {
        ctx->error = std::format("remote URI not allowed: {}", sv);
        return cgltf_result_file_not_found;
    }
    const fs::Path p = utf8_path(sv);
    if (!inside(ctx->sandbox, p)) {
        ctx->error = std::format("glTF reference escapes the asset directory: {}", sv);
        return cgltf_result_file_not_found;
    }
    auto bytes = fs::read_binary(p, 1ull << 31);
    if (!bytes) {
        ctx->error = bytes.error().message;
        return cgltf_result_file_not_found;
    }
    void* mem = std::malloc(std::max<std::size_t>(bytes->size(), 1));
    if (!mem) return cgltf_result_out_of_memory;
    if (!bytes->empty()) std::memcpy(mem, bytes->data(), bytes->size());
    *size = bytes->size();
    *data = mem;
    if (ctx->dependencies) ctx->dependencies->push_back(p);
    return cgltf_result_success;
}

void sandboxed_release(const cgltf_memory_options*, const cgltf_file_options*, void* data) { std::free(data); }

// Overflow-checked bounds validation of every buffer view and accessor, run before
// cgltf_validate(). cgltf <= 1.15 computes these sizes with unchecked arithmetic
// (CVE-2026-32845, CVE-2026-75148), so crafted counts or offsets could pass its checks and lead
// to out-of-bounds reads. Sparse indices are checked against the accessor count here too.
constexpr std::uint64_t kU64Max = ~std::uint64_t{0};
bool add_ok(std::uint64_t a, std::uint64_t b, std::uint64_t& out) {
    if (a > kU64Max - b) return false;
    out = a + b;
    return true;
}
bool mul_ok(std::uint64_t a, std::uint64_t b, std::uint64_t& out) {
    if (a != 0 && b > kU64Max / a) return false;
    out = a * b;
    return true;
}

// Largest element count accepted for one accessor. Far above any real asset (the importer reads
// at most 2 GiB files) and keeps count * components * sizeof(float) far from overflowing.
constexpr std::uint64_t kMaxAccessorCount = 1ull << 28;

bool range_fits(std::uint64_t offset, std::uint64_t length, std::uint64_t size) {
    std::uint64_t end = 0;
    return add_ok(offset, length, end) && end <= size;
}

// Bytes of a buffer view: its decoded copy (EXT_meshopt_compression) or its range of the buffer.
const std::uint8_t* view_bytes(const cgltf_buffer_view& v) {
    if (v.data) return static_cast<const std::uint8_t*>(v.data);
    if (!v.buffer || !v.buffer->data) return nullptr;
    return static_cast<const std::uint8_t*>(v.buffer->data) + v.offset;
}

// EXT_meshopt_compression / KHR_meshopt_compression (gltfpack, Blender "meshopt" export):
// decode every compressed buffer view into `view.data`, which cgltf reads before the buffer and
// frees in cgltf_free. The decoders are meshoptimizer's (already a dependency); every size is
// checked first because the file is untrusted. Fallback buffers stay unloaded (no uri).
constexpr std::uint64_t kMaxDecodedViewBytes = 1ull << 30;

Result<void> decode_meshopt(cgltf_data& data) {
    for (cgltf_size i = 0; i < data.buffer_views_count; ++i) {
        cgltf_buffer_view& v = data.buffer_views[i];
        if (!v.has_meshopt_compression) continue;
        const cgltf_meshopt_compression& mc = v.meshopt_compression;
        const auto fail = [&](std::string_view why) {
            return make_error(ErrorCode::ParseError, std::format("bufferView {}: meshopt {}", i, why));
        };
        if (!mc.buffer || !mc.buffer->data) return fail("source buffer is not loaded");
        if (!range_fits(mc.offset, mc.size, mc.buffer->size)) return fail("source range exceeds its buffer");
        std::uint64_t bytes = 0;
        if (mc.count == 0 || mc.stride == 0 || !mul_ok(mc.count, mc.stride, bytes) || bytes > kMaxDecodedViewBytes)
            return fail("count or stride is invalid");
        if (bytes != v.size) return fail("decoded size does not match byteLength");
        if (v.stride != 0 && v.stride != mc.stride) return fail("byteStride does not match");
        const bool index_mode = mc.mode == cgltf_meshopt_compression_mode_triangles || mc.mode == cgltf_meshopt_compression_mode_indices;
        if (mc.mode == cgltf_meshopt_compression_mode_attributes && (mc.stride % 4 != 0 || mc.stride > 256))
            return fail("attribute stride must be a multiple of 4 up to 256");
        if (index_mode && mc.stride != 2 && mc.stride != 4) return fail("index stride must be 2 or 4");
        if (mc.mode == cgltf_meshopt_compression_mode_triangles && mc.count % 3 != 0) return fail("triangle count is not a multiple of 3");
        if (index_mode && mc.filter != cgltf_meshopt_compression_filter_none) return fail("index data cannot be filtered");
        if (mc.filter == cgltf_meshopt_compression_filter_octahedral && mc.stride != 4 && mc.stride != 8)
            return fail("octahedral filter needs stride 4 or 8");
        if (mc.filter == cgltf_meshopt_compression_filter_quaternion && mc.stride != 8) return fail("quaternion filter needs stride 8");
        if (mc.filter == cgltf_meshopt_compression_filter_exponential && mc.stride % 4 != 0)
            return fail("exponential filter needs a stride that is a multiple of 4");
        void* dst = std::malloc(static_cast<std::size_t>(bytes)); // freed by cgltf_free (default allocator)
        if (!dst) return make_error(ErrorCode::OutOfMemory, std::format("bufferView {}: out of memory", i));
        v.data = dst;
        const auto* src = static_cast<const unsigned char*>(mc.buffer->data) + mc.offset;
        int rc = -1;
        switch (mc.mode) {
        case cgltf_meshopt_compression_mode_attributes:
            rc = meshopt_decodeVertexBuffer(dst, mc.count, mc.stride, src, mc.size);
            break;
        case cgltf_meshopt_compression_mode_triangles:
            rc = meshopt_decodeIndexBuffer(dst, mc.count, mc.stride, src, mc.size);
            break;
        case cgltf_meshopt_compression_mode_indices:
            rc = meshopt_decodeIndexSequence(dst, mc.count, mc.stride, src, mc.size);
            break;
        default: return fail("mode is invalid");
        }
        if (rc != 0) return fail(std::format("data is corrupt (decoder error {})", rc));
        switch (mc.filter) {
        case cgltf_meshopt_compression_filter_octahedral: meshopt_decodeFilterOct(dst, mc.count, mc.stride); break;
        case cgltf_meshopt_compression_filter_quaternion: meshopt_decodeFilterQuat(dst, mc.count, mc.stride); break;
        case cgltf_meshopt_compression_filter_exponential: meshopt_decodeFilterExp(dst, mc.count, mc.stride); break;
        default: break;
        }
    }
    return {};
}

Result<void> validate_accessors(const cgltf_data& data) {
    for (cgltf_size i = 0; i < data.buffer_views_count; ++i) {
        const cgltf_buffer_view& v = data.buffer_views[i];
        if (!v.buffer) return make_error(ErrorCode::ParseError, std::format("bufferView {} has no buffer", i));
        if (!v.data && !range_fits(v.offset, v.size, v.buffer->size))
            return make_error(ErrorCode::ParseError, std::format("bufferView {} exceeds its buffer", i));
        if (v.stride != 0 && (v.stride < 4 || v.stride > 252))
            return make_error(ErrorCode::ParseError, std::format("bufferView {} has invalid byteStride {}", i, v.stride));
    }
    for (cgltf_size i = 0; i < data.accessors_count; ++i) {
        const cgltf_accessor& a = data.accessors[i];
        if (a.component_type == cgltf_component_type_invalid || a.type == cgltf_type_invalid)
            return make_error(ErrorCode::ParseError, std::format("accessor {} has an invalid type", i));
        if (a.count == 0 || a.count > kMaxAccessorCount)
            return make_error(ErrorCode::ParseError, std::format("accessor {} has invalid count {}", i, a.count));
        const std::uint64_t element = cgltf_calc_size(a.type, a.component_type);
        if (a.buffer_view) {
            std::uint64_t span = 0;
            if (a.stride < element || !mul_ok(a.stride, a.count - 1, span) || !add_ok(span, element, span) ||
                !range_fits(a.offset, span, a.buffer_view->size))
                return make_error(ErrorCode::ParseError, std::format("accessor {} reads outside its bufferView", i));
            // glTF 2.0 3.6.2.4: the accessor's offset into the buffer and the view's stride are
            // multiples of the component size. cgltf reads components in place as 16- and 32-bit
            // words (index bounds in cgltf_validate), so a file that breaks this would make it
            // read misaligned (found by the glTF libFuzzer target, ADR-2497).
            const std::uint64_t component = cgltf_component_size(a.component_type);
            const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(view_bytes(*a.buffer_view)) + a.offset;
            if (component > 1 && (at % component != 0 || a.buffer_view->stride % component != 0))
                return make_error(ErrorCode::ParseError,
                                  std::format("accessor {} is not aligned to its {}-byte components", i, component));
        }
        if (!a.is_sparse) continue;
        const cgltf_accessor_sparse& sp = a.sparse;
        if (sp.count == 0 || sp.count > a.count)
            return make_error(ErrorCode::ParseError, std::format("accessor {}: invalid sparse count {}", i, sp.count));
        if (sp.indices_component_type != cgltf_component_type_r_8u && sp.indices_component_type != cgltf_component_type_r_16u &&
            sp.indices_component_type != cgltf_component_type_r_32u)
            return make_error(ErrorCode::ParseError, std::format("accessor {}: invalid sparse index type", i));
        if (!sp.indices_buffer_view || !sp.values_buffer_view || !view_bytes(*sp.indices_buffer_view) ||
            !view_bytes(*sp.values_buffer_view))
            return make_error(ErrorCode::ParseError, std::format("accessor {}: sparse data is missing", i));
        const std::uint64_t index_size = cgltf_component_size(sp.indices_component_type);
        std::uint64_t indices_len = 0, values_len = 0;
        if (!mul_ok(index_size, sp.count, indices_len) || !range_fits(sp.indices_byte_offset, indices_len, sp.indices_buffer_view->size) ||
            !mul_ok(element, sp.count, values_len) || !range_fits(sp.values_byte_offset, values_len, sp.values_buffer_view->size))
            return make_error(ErrorCode::ParseError, std::format("accessor {}: sparse data exceeds its bufferView", i));
        const std::uint8_t* idx = view_bytes(*sp.indices_buffer_view) + sp.indices_byte_offset;
        const std::uint64_t value_component = cgltf_component_size(a.component_type);
        if (reinterpret_cast<std::uintptr_t>(idx) % index_size != 0 ||
            reinterpret_cast<std::uintptr_t>(view_bytes(*sp.values_buffer_view) + sp.values_byte_offset) % value_component != 0)
            return make_error(ErrorCode::ParseError, std::format("accessor {}: sparse data is not aligned to its components", i));
        for (cgltf_size k = 0; k < sp.count; ++k) {
            std::uint64_t value = 0;
            const std::uint8_t* p = idx + k * index_size;
            for (std::uint64_t b = 0; b < index_size; ++b) value |= std::uint64_t{p[b]} << (8 * b);
            if (value >= a.count)
                return make_error(ErrorCode::ParseError,
                                  std::format("accessor {}: sparse index {} is outside its {} elements", i, value, a.count));
        }
    }
    return {};
}

const char* result_name(cgltf_result r) {
    switch (r) {
    case cgltf_result_data_too_short: return "data too short";
    case cgltf_result_unknown_format: return "unknown format";
    case cgltf_result_invalid_json: return "invalid JSON";
    case cgltf_result_invalid_gltf: return "invalid glTF";
    case cgltf_result_invalid_options: return "invalid options";
    case cgltf_result_file_not_found: return "file not found";
    case cgltf_result_io_error: return "I/O error";
    case cgltf_result_out_of_memory: return "out of memory";
    case cgltf_result_legacy_gltf: return "legacy glTF 1.0 is not supported";
    default: return "error";
    }
}

struct DataGuard {
    cgltf_data* data{nullptr};
    // Buffer views made for decoded KHR_draco_mesh_compression attributes (decode_draco). They
    // are not in data->buffer_views, so their bytes are freed here rather than by cgltf_free.
    // Each view has its own buffer holding the same bytes: cgltf_validate reads index bounds
    // through buffer_view->buffer->data rather than buffer_view->data.
    std::deque<cgltf_buffer_view> draco_views;
    std::deque<cgltf_buffer> draco_buffers;
    ~DataGuard() {
        for (cgltf_buffer_view& v : draco_views) std::free(v.data);
        if (data) cgltf_free(data);
    }
};

// KHR_draco_mesh_compression (ADR-0801): decode each compressed primitive with Google's Draco
// decoder and give its index and attribute accessors a decoded buffer view in the accessor's own
// component type, so the rest of the importer reads them like uncompressed data. The file is
// untrusted: every count, id and size is checked, and a corrupt stream fails the import with a
// message. Accessors shared by several Draco primitives are decoded once (from the first).
Result<void> decode_draco(DataGuard& guard) {
    cgltf_data& data = *guard.data;
    std::set<const cgltf_accessor*> decoded;
    const auto store = [&](cgltf_accessor& a, void* bytes, std::uint64_t size) {
        cgltf_buffer& b = guard.draco_buffers.emplace_back();
        b.size = static_cast<cgltf_size>(size);
        b.data = bytes;
        b.data_free_method = cgltf_data_free_method_none;
        cgltf_buffer_view& v = guard.draco_views.emplace_back();
        v.buffer = &b;
        v.offset = 0;
        v.size = static_cast<cgltf_size>(size);
        v.data = bytes;
        a.buffer_view = &v;
        a.offset = 0;
        a.stride = cgltf_calc_size(a.type, a.component_type);
        a.is_sparse = 0;
        decoded.insert(&a);
    };
    for (cgltf_size mi = 0; mi < data.meshes_count; ++mi) {
        for (cgltf_size pi = 0; pi < data.meshes[mi].primitives_count; ++pi) {
            cgltf_primitive& prim = data.meshes[mi].primitives[pi];
            if (!prim.has_draco_mesh_compression) continue;
            const auto fail = [&](std::string_view why) {
                return make_error(ErrorCode::ParseError, std::format("mesh {} primitive {}: Draco {}", mi, pi, why));
            };
            const cgltf_draco_mesh_compression& dmc = prim.draco_mesh_compression;
            if (!dmc.buffer_view) return fail("bufferView is missing");
            cgltf_buffer_view& bv = *dmc.buffer_view;
            if (!bv.data && (!bv.buffer || !bv.buffer->data || !range_fits(bv.offset, bv.size, bv.buffer->size)))
                return fail("bufferView is out of range or not loaded");
            const std::uint8_t* src = view_bytes(bv);
            if (!src || bv.size == 0) return fail("bufferView has no data");
            // Refuse bitstreams that carry Draco metadata (header flag 0x8000 after "DRACO", the
            // version bytes, encoder type and method). glTF never uses it, and Draco's metadata
            // decoder has open OSS-Fuzz memory-safety reports (OSV-2020-778/800/824/828,
            // OSV-2021-1082, tools/deps/dependencies.json "osv_ignore"; ADR-0950).
            if (bv.size >= 11 && std::memcmp(src, "DRACO", 5) == 0 &&
                ((static_cast<unsigned>(src[9]) | (static_cast<unsigned>(src[10]) << 8)) & 0x8000u) != 0)
                return fail("data carries metadata, which glTF does not use and Gamut does not decode");
            draco::DecoderBuffer buffer;
            buffer.Init(reinterpret_cast<const char*>(src), bv.size);
            draco::Decoder decoder;
            auto status_or = decoder.DecodeMeshFromBuffer(&buffer);
            if (!status_or.ok()) return fail(std::format("data is corrupt ({})", status_or.status().error_msg_string()));
            const std::unique_ptr<draco::Mesh> mesh = std::move(status_or).value();
            if (!mesh) return fail("decoder returned no mesh");
            const std::uint64_t points = mesh->num_points();
            const std::uint64_t corners = static_cast<std::uint64_t>(mesh->num_faces()) * 3;
            if (points == 0 || points > kMaxAccessorCount || corners > kMaxAccessorCount)
                return fail("vertex or face count is invalid");

            if (!prim.indices) return fail("primitive has no indices accessor");
            cgltf_accessor& ia = *prim.indices;
            if (!decoded.contains(&ia)) {
                if (ia.type != cgltf_type_scalar || ia.count != corners)
                    return fail(std::format("indices accessor count {} does not match {} decoded corners", ia.count, corners));
                const std::uint64_t isize = cgltf_component_size(ia.component_type);
                const std::uint64_t max_index = isize == 1 ? 0xffu : isize == 2 ? 0xffffu : 0xffffffffu;
                if (ia.component_type != cgltf_component_type_r_8u && ia.component_type != cgltf_component_type_r_16u &&
                    ia.component_type != cgltf_component_type_r_32u)
                    return fail("indices accessor has an invalid component type");
                if (points - 1 > max_index) return fail("decoded vertices do not fit the indices component type");
                auto* out = static_cast<std::uint8_t*>(std::malloc(static_cast<std::size_t>(corners * isize)));
                if (!out) return make_error(ErrorCode::OutOfMemory, "Draco indices: out of memory");
                for (draco::FaceIndex f(0); f < mesh->num_faces(); ++f) {
                    const draco::Mesh::Face& face = mesh->face(f);
                    for (int c = 0; c < 3; ++c) {
                        const std::uint32_t idx = face[c].value();
                        std::uint8_t* dst = out + (static_cast<std::uint64_t>(f.value()) * 3 + static_cast<std::uint64_t>(c)) * isize;
                        if (idx >= points) {
                            std::free(out);
                            return fail("face references a vertex outside the mesh");
                        }
                        if (isize == 1) *dst = static_cast<std::uint8_t>(idx);
                        else if (isize == 2) {
                            const auto v = static_cast<std::uint16_t>(idx);
                            std::memcpy(dst, &v, 2);
                        } else std::memcpy(dst, &idx, 4);
                    }
                }
                store(ia, out, corners * isize);
            }

            for (cgltf_size k = 0; k < dmc.attributes_count; ++k) {
                const cgltf_attribute& da = dmc.attributes[k];
                // cgltf resolves each Draco attribute id as if it were an accessor index.
                if (!da.data || !da.name) return fail("attribute id is invalid");
                const auto unique_id = static_cast<std::uint32_t>(da.data - data.accessors);
                cgltf_accessor* acc = nullptr;
                for (cgltf_size a = 0; a < prim.attributes_count; ++a)
                    if (prim.attributes[a].name && std::strcmp(prim.attributes[a].name, da.name) == 0) acc = prim.attributes[a].data;
                if (!acc) continue; // a Draco attribute the primitive does not use
                if (decoded.contains(acc)) continue;
                const draco::PointAttribute* pa = mesh->GetAttributeByUniqueId(unique_id);
                if (!pa) return fail(std::format("attribute {} (id {}) is not in the stream", da.name, unique_id));
                const int comps = static_cast<int>(cgltf_num_components(acc->type));
                if (acc->count != points) return fail(std::format("{} accessor count {} does not match {} decoded vertices", da.name, acc->count, points));
                if (comps < 1 || comps > 4 || pa->num_components() < 1)
                    return fail(std::format("{} has an unsupported component count", da.name));
                const std::uint64_t element = cgltf_calc_size(acc->type, acc->component_type);
                std::uint64_t bytes = 0;
                if (element == 0) return fail(std::format("{} has an unsupported component type", da.name));
                if (!mul_ok(element, points, bytes) || bytes > kMaxDecodedViewBytes) return fail(std::format("{} is too large", da.name));
                auto* out = static_cast<std::uint8_t*>(std::malloc(static_cast<std::size_t>(bytes)));
                if (!out) return make_error(ErrorCode::OutOfMemory, "Draco attribute: out of memory");
                bool ok = true;
                const auto n = static_cast<std::int8_t>(comps);
                for (std::uint32_t p = 0; p < points && ok; ++p) {
                    const draco::AttributeValueIndex avi = pa->mapped_index(draco::PointIndex(p));
                    if (avi.value() >= pa->size()) {
                        ok = false;
                        break;
                    }
                    void* dst = out + p * element;
                    switch (acc->component_type) {
                    case cgltf_component_type_r_32f: ok = pa->ConvertValue<float>(avi, n, static_cast<float*>(dst)); break;
                    case cgltf_component_type_r_8u: ok = pa->ConvertValue<std::uint8_t>(avi, n, static_cast<std::uint8_t*>(dst)); break;
                    case cgltf_component_type_r_8: ok = pa->ConvertValue<std::int8_t>(avi, n, static_cast<std::int8_t*>(dst)); break;
                    case cgltf_component_type_r_16u: ok = pa->ConvertValue<std::uint16_t>(avi, n, static_cast<std::uint16_t*>(dst)); break;
                    case cgltf_component_type_r_16: ok = pa->ConvertValue<std::int16_t>(avi, n, static_cast<std::int16_t*>(dst)); break;
                    case cgltf_component_type_r_32u: ok = pa->ConvertValue<std::uint32_t>(avi, n, static_cast<std::uint32_t*>(dst)); break;
                    default: ok = false;
                    }
                }
                if (!ok) {
                    std::free(out);
                    return fail(std::format("{} values could not be converted to the accessor type", da.name));
                }
                store(*acc, out, bytes);
            }
        }
    }
    return {};
}

class GltfImporter {
public:
    GltfImporter(const fs::Path& path, const ModelImportSettings& settings, cgltf_options& options, ReadContext& ctx,
                 ImportResult& result)
        : path_(path), settings_(settings), options_(options), ctx_(ctx), result_(result) {}

    Result<CookedModel> run(cgltf_data* data) {
        data_ = data;
        // Meshes: one ModelMesh per triangle primitive.
        mesh_map_.resize(data->meshes_count);
        collect_lod_chains();
        for (cgltf_size mi = 0; mi < data->meshes_count; ++mi) {
            const cgltf_mesh& mesh = data->meshes[mi];
            if (lod_level_mesh_[mi]) continue; // read into its LOD 0 mesh instead (ADR-1369)
            for (cgltf_size pi = 0; pi < mesh.primitives_count; ++pi) {
                if (import_cancel_requested()) return import_cancelled_error(); // ADR-1143
                auto r = import_primitive(mesh, pi);
                if (!r) return std::move(r).error();
                if (r->data.vertices.empty()) continue;
                attach_authored_lods(mi, pi, r->data);
                attach_pose_network(mi, pi, *r);
                if (settings_.optimize_meshes) {
                    render::LodSettings lod;
                    lod.max_lods = settings_.lods;
                    lod.max_error = settings_.lod_error;
                    if (r->data.lods.empty()) render::generate_lods(r->data, lod); // authored levels win
                    std::vector<std::uint32_t> moved;
                    render::optimize_mesh(r->data, r->pose_positions.empty() ? nullptr : &moved);
                    if (!r->pose_positions.empty()) { // the position map follows the renumbering
                        std::vector<std::uint32_t> pp(r->data.vertices.size(), ~0u);
                        for (std::size_t v = 0; v < moved.size() && v < r->pose_positions.size(); ++v)
                            if (moved[v] < pp.size()) pp[moved[v]] = r->pose_positions[v];
                        r->pose_positions = std::move(pp);
                    }
                    if (settings_.virtual_geometry)
                        render::attach_virtual_geometry(r->data, settings_.virtual_geometry_min_triangles);
                }
                mesh_map_[mi].push_back(static_cast<std::uint32_t>(model_.meshes.size()));
                model_.meshes.push_back(std::move(r).value());
            }
        }
        if (import_cancel_requested()) return import_cancelled_error();
        if (model_.materials.empty()) default_material();
        // Nodes: depth-first from the scene roots so parents precede children.
        const cgltf_scene* scene = data->scene ? data->scene : (data->scenes_count ? &data->scenes[0] : nullptr);
        if (scene) {
            for (cgltf_size i = 0; i < scene->nodes_count; ++i) add_node(scene->nodes[i], -1, 0);
        } else {
            for (cgltf_size i = 0; i < data->nodes_count; ++i)
                if (!data->nodes[i].parent) add_node(&data->nodes[i], -1, 0);
        }
        if (model_.nodes.empty()) {
            // No scene graph: expose every mesh at the origin.
            for (cgltf_size mi = 0; mi < data->meshes_count; ++mi) {
                ModelNode n;
                n.name = data->meshes[mi].name ? data->meshes[mi].name : std::format("mesh{}", mi);
                n.meshes = mesh_map_[mi];
                model_.nodes.push_back(std::move(n));
            }
        }
        for (auto& n : model_.nodes) {
            if (n.parent < 0) {
                n.translation = n.translation * settings_.scale;
                n.scale = n.scale * settings_.scale;
            }
        }
        import_skins();
        bind_pose_networks();
        import_animations();
        // Scenes of only lights/cameras (lighting rigs, camera paths) are valid models.
        if (model_.meshes.empty() && model_.lights.empty() && model_.cameras.empty())
            return make_error(ErrorCode::InvalidArgument, "glTF contains no triangle meshes, lights or cameras");
        if (auto st = validate_model(model_); !st)
            return make_error(ErrorCode::ParseError, std::format("{}: {}", path_.filename().string(), st.error().message));
        return std::move(model_);
    }

private:
    void warn(std::string w) { result_.warnings.push_back(std::move(w)); }

    // MSFT_lod (ADR-1369): a node's "ids" list coarser stand-in nodes. When every primitive of a
    // level reuses the POSITION accessor of one of LOD 0's primitives (a level that only swaps the
    // index list, as MIMIC's baked LODs do), the level's indices become that primitive's MeshLod and
    // the level's own mesh is not imported. Levels with their own vertices are left as they were:
    // imported as separate meshes, the LOD 0 mesh getting generated levels.
    struct AuthoredLod {
        const cgltf_mesh* mesh{nullptr};
        float error{-1.0f};    // mesh units, from the level node's extras "gamut_lod_error"; < 0 unknown
        float coverage{-1.0f}; // MSFT_screencoverage of the previous level (switch to this one below it)
    };

    static const cgltf_accessor* position_of(const cgltf_primitive& p) {
        for (cgltf_size a = 0; a < p.attributes_count; ++a)
            if (p.attributes[a].type == cgltf_attribute_type_position) return p.attributes[a].data;
        return nullptr;
    }

    static json::Value parse_json(const char* text) {
        if (!text) return {};
        auto v = json::parse(text);
        return v ? std::move(v).value() : json::Value{};
    }

    // GAMUT_pose_correctives (ADR-1378): a mesh-level network whose vertex map indexes the POSITION
    // accessor its primitives share. Parsed once per glTF mesh; primitives with that vertex count
    // get the per-vertex position map.
    void attach_pose_network(cgltf_size mi, cgltf_size pi, ModelMesh& out) {
        if (pose_net_of_.empty()) pose_net_of_.assign(data_->meshes_count, -2);
        const cgltf_mesh& mesh = data_->meshes[mi];
        if (pose_net_of_[mi] == -2) {
            pose_net_of_[mi] = -1;
            for (cgltf_size e = 0; e < mesh.extensions_count; ++e) {
                if (!mesh.extensions[e].name || std::string_view(mesh.extensions[e].name) != "GAMUT_pose_correctives") continue;
                const json::Value ext = parse_json(mesh.extensions[e].data);
                const json::Value* bvv = ext.find("bufferView");
                const std::int64_t bv = bvv ? bvv->as_int(-1) : -1;
                if (bv < 0 || static_cast<cgltf_size>(bv) >= data_->buffer_views_count) break;
                const cgltf_buffer_view& view = data_->buffer_views[bv];
                if (!view.buffer || !view.buffer->data || view.offset + view.size > view.buffer->size) break;
                std::vector<std::uint32_t> vmap;
                auto net = parse_pose_network({static_cast<const std::uint8_t*>(view.buffer->data) + view.offset, view.size}, 65535, vmap);
                if (!net) {
                    warn(std::format("{}: {}; run-time correctives skipped", mesh.name ? mesh.name : "mesh", net.error().message));
                    break;
                }
                pose_net_of_[mi] = static_cast<std::int32_t>(model_.pose_networks.size());
                model_.pose_networks.push_back(std::move(net).value());
                pose_vertex_maps_.push_back(std::move(vmap));
                break;
            }
        }
        const std::int32_t ni = pose_net_of_[mi];
        if (ni < 0) return;
        const std::vector<std::uint32_t>& vmap = pose_vertex_maps_[static_cast<std::size_t>(ni)];
        const cgltf_accessor* pos = position_of(mesh.primitives[pi]);
        if (!pos || pos->count != vmap.size() || out.data.vertices.size() != vmap.size()) return;
        out.pose_network = ni;
        out.pose_positions = vmap;
    }

    // Each network drives the skin of a node that instances one of its meshes; networks whose
    // drivers do not fit that skin (or with no skinned node) are dropped.
    void bind_pose_networks() {
        if (model_.pose_networks.empty()) return;
        std::vector<std::int32_t> keep(model_.pose_networks.size(), -1);
        std::vector<ModelPoseNetwork> kept;
        for (std::size_t k = 0; k < model_.pose_networks.size(); ++k) {
            std::int32_t skin = -1;
            for (const ModelNode& n : model_.nodes)
                for (const std::uint32_t m : n.meshes)
                    if (skin < 0 && n.skin >= 0 && m < model_.meshes.size() && model_.meshes[m].pose_network == std::int32_t(k)) skin = n.skin;
            ModelPoseNetwork& net = model_.pose_networks[k];
            if (skin < 0 || !validate_pose_network(net, model_.skins[std::size_t(skin)].joints.size()).empty()) {
                warn("GAMUT_pose_correctives: no matching skin; run-time correctives skipped");
                continue;
            }
            net.skin = static_cast<std::uint32_t>(skin);
            keep[k] = static_cast<std::int32_t>(kept.size());
            kept.push_back(std::move(net));
        }
        model_.pose_networks = std::move(kept);
        for (ModelMesh& m : model_.meshes) {
            if (m.pose_network < 0) continue;
            m.pose_network = keep[std::size_t(m.pose_network)];
            if (m.pose_network < 0) m.pose_positions.clear();
        }
        pose_vertex_maps_.clear();
    }

    void collect_lod_chains() {
        lod_level_mesh_.assign(data_->meshes_count, false);
        lod_chains_.assign(data_->meshes_count, {});
        std::vector<bool> level_node(data_->nodes_count, false);
        for (cgltf_size ni = 0; ni < data_->nodes_count; ++ni) {
            const cgltf_node& node = data_->nodes[ni];
            if (!node.mesh) continue;
            const std::size_t mi = static_cast<std::size_t>(node.mesh - data_->meshes);
            if (!lod_chains_[mi].empty()) continue; // the first node's chain wins
            const cgltf_extension* ext = nullptr;
            for (cgltf_size e = 0; e < node.extensions_count; ++e)
                if (node.extensions[e].name && std::string_view(node.extensions[e].name) == "MSFT_lod") ext = &node.extensions[e];
            if (!ext) continue;
            const json::Value msft = parse_json(ext->data);
            const json::Value* ids = msft.find("ids");
            if (!ids || !ids->is_array()) continue;
            const json::Value extras = parse_json(node.extras.data);
            const json::Value* coverage = extras.find("MSFT_screencoverage");
            std::vector<AuthoredLod> chain;
            std::vector<cgltf_size> nodes;
            bool shared = true;
            for (std::size_t l = 0; l < ids->as_array().size() && chain.size() + 1 < render::kMaxMeshLods; ++l) {
                const std::int64_t id = ids->as_array()[l].as_int(-1);
                if (id < 0 || static_cast<cgltf_size>(id) >= data_->nodes_count) continue;
                const cgltf_node& level = data_->nodes[id];
                if (!level.mesh || level.mesh == node.mesh) continue;
                // Every primitive must reuse one of LOD 0's vertex buffers.
                for (cgltf_size q = 0; q < level.mesh->primitives_count && shared; ++q) {
                    const cgltf_primitive& lp = level.mesh->primitives[q];
                    bool found = lp.type == cgltf_primitive_type_triangles && lp.indices && position_of(lp);
                    if (found) {
                        found = false;
                        for (cgltf_size p = 0; p < node.mesh->primitives_count && !found; ++p)
                            found = position_of(node.mesh->primitives[p]) == position_of(lp);
                    }
                    shared = found;
                }
                AuthoredLod a;
                a.mesh = level.mesh;
                // Keep the parsed extras alive while reading from them: find() points into the value.
                const json::Value level_extras = parse_json(level.extras.data);
                if (const json::Value* e = level_extras.find("gamut_lod_error")) a.error = e->as_float(-1.0f);
                if (coverage && coverage->is_array() && l < coverage->as_array().size())
                    a.coverage = coverage->as_array()[l].as_float(-1.0f);
                chain.push_back(a);
                nodes.push_back(static_cast<cgltf_size>(id));
            }
            if (!shared || chain.empty()) continue;
            for (const cgltf_size id : nodes) level_node[id] = true;
            lod_chains_[mi] = std::move(chain);
        }
        // A level mesh is skipped only when nothing but LOD lists reference it.
        for (cgltf_size ni = 0; ni < data_->nodes_count; ++ni)
            if (level_node[ni]) lod_level_mesh_[static_cast<std::size_t>(data_->nodes[ni].mesh - data_->meshes)] = true;
        for (cgltf_size ni = 0; ni < data_->nodes_count; ++ni)
            if (!level_node[ni] && data_->nodes[ni].mesh)
                lod_level_mesh_[static_cast<std::size_t>(data_->nodes[ni].mesh - data_->meshes)] = false;
        for (std::size_t mi = 0; mi < lod_chains_.size(); ++mi)
            if (lod_level_mesh_[mi]) lod_chains_[mi].clear(); // a level is not itself a chain head
    }

    // The levels of LOD 0 primitive `pi` of mesh `mi`: the indices of the level primitive with the
    // same POSITION accessor and material (none: the part is gone at that level). Errors without
    // "gamut_lod_error" come from the switch coverage (the level whose error spans
    // lod_error_pixels at that coverage of a 1080-pixel screen) or, with neither, 1 % of the mesh's
    // size per level; they never decrease.
    void attach_authored_lods(cgltf_size mi, cgltf_size pi, render::MeshData& data) {
        const std::vector<AuthoredLod>& chain = lod_chains_[mi];
        if (chain.empty()) return;
        const cgltf_primitive& prim = data_->meshes[mi].primitives[pi];
        const cgltf_accessor* pos = position_of(prim);
        math::Vec3 lo = data.vertices[0].position, hi = lo;
        for (const render::Vertex3D& v : data.vertices) {
            lo = math::min(lo, v.position);
            hi = math::max(hi, v.position);
        }
        const math::Vec3 ext = hi - lo;
        const float size = std::max({ext.x, ext.y, ext.z, 1e-6f});
        float floor = 0.0f;
        for (std::size_t l = 0; l < chain.size(); ++l) {
            render::MeshLod lod;
            for (cgltf_size q = 0; q < chain[l].mesh->primitives_count; ++q) {
                const cgltf_primitive& lp = chain[l].mesh->primitives[q];
                if (position_of(lp) != pos || lp.material != prim.material || !lp.indices) continue;
                lod.indices.resize(lp.indices->count / 3 * 3);
                for (std::size_t i = 0; i < lod.indices.size(); ++i) {
                    const auto v = static_cast<std::uint32_t>(cgltf_accessor_read_index(lp.indices, i));
                    lod.indices[i] = v < data.vertices.size() ? v : 0;
                }
                break;
            }
            float error = chain[l].error;
            if (!(error > 0.0f) && chain[l].coverage > 0.0f) error = size / (chain[l].coverage * 1080.0f);
            if (!(error > 0.0f)) error = 0.01f * size * static_cast<float>(l + 1);
            lod.error = std::max(error, floor);
            floor = lod.error;
            data.lods.push_back(std::move(lod));
        }
    }

    std::uint32_t default_material() {
        if (default_material_ < 0) {
            ModelMaterial m;
            m.name = "Default";
            m.metallic = 0.0f;
            m.roughness = 0.5f;
            default_material_ = static_cast<std::int32_t>(model_.materials.size());
            model_.materials.push_back(m);
        }
        return static_cast<std::uint32_t>(default_material_);
    }

    Result<render::Image> load_image(const cgltf_image& image) {
        auto bytes = image_bytes(image);
        if (!bytes) return std::move(bytes).error();
        return render::decode_image(*bytes);
    }

    // The encoded bytes of a glTF image: its buffer view, data URI or external file.
    Result<std::vector<std::uint8_t>> image_bytes(const cgltf_image& image) {
        std::vector<std::uint8_t> bytes;
        if (image.buffer_view) {
            const cgltf_buffer_view& bv = *image.buffer_view;
            if (!bv.data && (!bv.buffer || !bv.buffer->data || !range_fits(bv.offset, bv.size, bv.buffer->size)))
                return make_error(ErrorCode::ParseError, "image buffer view out of range");
            const auto* p = view_bytes(bv);
            if (!p) return make_error(ErrorCode::ParseError, "image buffer view has no data");
            bytes.assign(p, p + bv.size);
        } else if (image.uri) {
            const std::string_view uri(image.uri);
            if (uri.starts_with("data:")) {
                const auto comma = uri.find(";base64,");
                if (comma == std::string_view::npos) return make_error(ErrorCode::Unsupported, "non-base64 data URI image");
                const std::string_view b64 = uri.substr(comma + 8);
                std::size_t padding = 0;
                if (b64.ends_with("==")) padding = 2;
                else if (b64.ends_with("=")) padding = 1;
                const cgltf_size size = b64.size() / 4 * 3 - padding;
                void* out = nullptr;
                if (cgltf_load_buffer_base64(&options_, size, std::string(b64).c_str(), &out) != cgltf_result_success)
                    return make_error(ErrorCode::ParseError, "invalid base64 image");
                bytes.assign(static_cast<std::uint8_t*>(out), static_cast<std::uint8_t*>(out) + size);
                std::free(out);
            } else {
                std::string decoded(uri);
                cgltf_decode_uri(decoded.data());
                decoded.resize(std::strlen(decoded.c_str()));
                const fs::Path full = path_.parent_path() / utf8_path(decoded);
                cgltf_size size = 0;
                void* data = nullptr;
                const std::string full_s = full.string();
                if (sandboxed_read(nullptr, &options_.file, full_s.c_str(), &size, &data) != cgltf_result_success)
                    return make_error(ErrorCode::NotFound, ctx_.error);
                bytes.assign(static_cast<std::uint8_t*>(data), static_cast<std::uint8_t*>(data) + size);
                std::free(data);
            }
        } else {
            return make_error(ErrorCode::ParseError, "image has neither uri nor bufferView");
        }
        return bytes;
    }

    // The image a texture samples: an extension source when present (EXT_texture_webp, ADR-0802;
    // KHR_texture_basisu, ADR-0803; render::decode_image reads both), else the core `source`.
    // Extension sources win because a core fallback is often only a small placeholder.
    static const cgltf_image* image_of(const cgltf_texture* t) {
        if (!t) return nullptr;
        if (t->has_webp && t->webp_image) return t->webp_image;
        if (t->has_basisu && t->basisu_image) return t->basisu_image;
        return t->image;
    }

    // `alpha_cutoff` > 0: the texture feeds an alpha-tested (MASK) material, so its mips keep the
    // alpha-test coverage of the source (render::preserve_alpha_coverage).
    std::int32_t texture(const cgltf_texture_view& view, bool srgb, const char* slot, float alpha_cutoff = 0.0f) {
        if (!view.texture || !settings_.import_textures) return -1;
        if (import_cancel_requested()) return -1; // the import fails as cancelled after the meshes
        const cgltf_image* image = image_of(view.texture);
        if (!image) {
            warn(std::format("{} texture has no image source; skipped", slot));
            return -1;
        }
        if (view.texcoord != 0) warn(std::format("{} texture uses TEXCOORD_{}; only TEXCOORD_0 is supported", slot, view.texcoord));
        const auto key = std::make_tuple(image, srgb, alpha_cutoff);
        if (const auto it = textures_.find(key); it != textures_.end()) return it->second;
        auto bytes = image_bytes(*image);
        std::int32_t index = -1;
        // KHR_texture_basisu (ADR-0805): the file's mips and directly transcoded block variants.
        if (bytes && render::is_ktx2_image(*bytes)) {
            std::string name = image->name ? image->name : std::format("image{}", image - data_->images);
            // On failure the generic path below reports the decode or compression error.
            if (auto cooked = cook_ktx2_texture(*bytes, name, srgb, true, settings_.max_texture_size, alpha_cutoff,
                                                settings_.texture_compression);
                cooked && *cooked) {
                index = static_cast<std::int32_t>(model_.textures.size());
                strip_rgba8_levels(**cooked, settings_.rgba8_max_size);
                model_.textures.push_back(std::move(**cooked));
                textures_.emplace(key, index);
                return index;
            }
        }
        Result<render::Image> img = bytes ? render::decode_image(*bytes) : Result<render::Image>(std::move(bytes).error());
        if (!img) {
            warn(std::format("{} texture '{}': {}", slot, image->name ? image->name : (image->uri ? image->uri : "?"),
                             img.error().message));
        } else {
            std::string name = image->name ? image->name : std::format("image{}", image - data_->images);
            index = static_cast<std::int32_t>(model_.textures.size());
            CookedTexture t = cook_texture(*img, std::move(name), srgb, true, settings_.max_texture_size, alpha_cutoff);
            if (auto r = compress_cooked_texture(t, settings_.texture_compression); !r)
                warn(std::format("{} texture '{}': {}", slot, t.name, r.error().message));
            strip_rgba8_levels(t, settings_.rgba8_max_size);
            model_.textures.push_back(std::move(t));
        }
        textures_.emplace(key, index);
        return index;
    }

    // glTF occlusion (ADR-0139): Gamut reads ambient occlusion from the red channel of the
    // metallic-roughness texture, glTF's packed ORM layout. A shared ORM image is used as it is;
    // a separate occlusion image is merged into the metallic-roughness one (or, without one, into
    // a texture whose roughness and metallic channels are 1, leaving the factors unchanged).
    [[nodiscard]] bool separate_occlusion(const cgltf_material& m) const {
        const cgltf_texture_view& occ = m.occlusion_texture;
        const cgltf_texture_view& mr = m.pbr_metallic_roughness.metallic_roughness_texture;
        return settings_.import_textures && image_of(occ.texture) && image_of(mr.texture) &&
               image_of(occ.texture) != image_of(mr.texture);
    }
    void occlusion(const cgltf_texture_view& occ, const cgltf_texture_view* mr, ModelMaterial& out) {
        if (!occ.texture || !settings_.import_textures) return;
        const cgltf_image* occ_image = image_of(occ.texture);
        const cgltf_image* mr_image = mr ? image_of(mr->texture) : nullptr;
        if (!occ_image) {
            warn("occlusion texture has no image source; skipped");
            if (mr_image) out.metallic_roughness_texture = texture(*mr, false, "metallicRoughness");
            return;
        }
        if (occ.texcoord != 0) warn(std::format("occlusion texture uses TEXCOORD_{}; only TEXCOORD_0 is supported", occ.texcoord));
        const float strength = std::clamp(occ.scale, 0.0f, 1.0f);
        if (occ_image == mr_image) {
            if (out.metallic_roughness_texture >= 0) out.occlusion_strength = strength;
            return;
        }
        const auto key = std::make_pair(occ_image, mr_image);
        if (const auto it = orm_textures_.find(key); it != orm_textures_.end()) {
            if (it->second >= 0) {
                out.metallic_roughness_texture = it->second;
                out.occlusion_strength = strength;
            } else if (mr_image) {
                out.metallic_roughness_texture = texture(*mr, false, "metallicRoughness");
            }
            return;
        }
        std::int32_t index = -1;
        auto ao = load_image(*occ_image);
        if (!ao) {
            warn(std::format("occlusion texture: {}", ao.error().message));
        } else {
            render::Image orm;
            bool ok = true;
            if (mr_image) {
                auto base = load_image(*mr_image);
                if (!base || base->width != ao->width || base->height != ao->height) {
                    warn("occlusion texture differs in size from the metallic-roughness texture; occlusion skipped");
                    ok = false;
                } else {
                    orm = std::move(*base);
                }
            } else {
                orm.width = ao->width;
                orm.height = ao->height;
                orm.pixels.assign(ao->pixels.size(), 255);
            }
            if (ok) {
                for (std::size_t i = 0; i < orm.pixels.size(); i += 4) orm.pixels[i] = ao->pixels[i];
                std::string name = (occ_image->name ? std::string(occ_image->name) : std::format("image{}", occ_image - data_->images)) + "_orm";
                CookedTexture t = cook_texture(orm, std::move(name), false, true, settings_.max_texture_size);
                if (auto r = compress_cooked_texture(t, settings_.texture_compression); !r)
                    warn(std::format("occlusion texture '{}': {}", t.name, r.error().message));
                strip_rgba8_levels(t, settings_.rgba8_max_size);
                index = static_cast<std::int32_t>(model_.textures.size());
                model_.textures.push_back(std::move(t));
            }
        }
        orm_textures_.emplace(key, index);
        if (index >= 0) {
            out.metallic_roughness_texture = index;
            out.occlusion_strength = strength;
        } else if (mr_image) {
            out.metallic_roughness_texture = texture(*mr, false, "metallicRoughness"); // without occlusion
        }
    }

    // Expression wrinkle maps (ADR-1381) from the material extras "gamut_wrinkles" that MIMIC
    // writes (ADR-0696): texture indices of WM1..3, CM1..3 and four RGBA masks, plus sixteen
    // regions {name, map, mask, channel, drivers {expression: gain}}. Incomplete data is skipped.
    void wrinkles(const cgltf_material& m, ModelMaterial& out) {
        if (!settings_.import_textures) return;
        const json::Value extras = parse_json(m.extras.data);
        const json::Value* wr = extras.find("gamut_wrinkles");
        if (!wr || !wr->is_object()) return;
        ModelWrinkles w;
        bool ok = true;
        const auto textures = [&](const char* key, std::int32_t* dst, std::size_t n, bool srgb) {
            const json::Value* a = wr->find(key);
            if (!a || !a->is_array() || a->size() != n) {
                ok = false;
                return;
            }
            for (std::size_t k = 0; k < n && ok; ++k) {
                const std::int64_t t = (*a)[k].as_int(-1);
                if (t < 0 || static_cast<cgltf_size>(t) >= data_->textures_count) {
                    ok = false;
                    break;
                }
                cgltf_texture_view view{};
                view.texture = &data_->textures[t];
                dst[k] = texture(view, srgb, "wrinkle");
                ok = dst[k] >= 0;
            }
        };
        textures("normal", w.normal, 3, false);
        textures("color", w.color, 3, true);
        textures("masks", w.mask, 4, false);
        const json::Value* regions = wr->find("regions");
        if (ok && regions && regions->is_array()) {
            for (const json::Value& r : regions->as_array()) {
                ModelWrinkleRegion rg;
                rg.name = r["name"].as_string_or("");
                const std::int64_t map = r["map"].as_int(-1), mask = r["mask"].as_int(-1), channel = r["channel"].as_int(-1);
                if (map < 0 || map > 2 || mask < 0 || mask > 3 || channel < 0 || channel > 3) {
                    ok = false;
                    break;
                }
                rg.map = static_cast<std::uint8_t>(map);
                rg.mask = static_cast<std::uint8_t>(mask);
                rg.channel = static_cast<std::uint8_t>(channel);
                if (const json::Value* d = r.find("drivers"); d && d->is_object())
                    for (const auto& [name, gain] : d->as_object())
                        if (gain.is_number() && std::isfinite(gain.as_float())) rg.drivers.emplace_back(name, gain.as_float());
                w.regions.push_back(std::move(rg));
            }
        }
        if (!ok || w.regions.empty() || w.regions.size() > 16) {
            warn(out.name + ": incomplete gamut_wrinkles extras; expression wrinkle maps skipped");
            return;
        }
        out.wrinkles = std::move(w);
    }

    std::uint32_t material(const cgltf_material* m) {
        if (!m) return default_material();
        if (const auto it = materials_.find(m); it != materials_.end()) return it->second;
        ModelMaterial out;
        out.name = m->name ? m->name : std::format("material{}", m - data_->materials);
        switch (m->alpha_mode) {
        case cgltf_alpha_mode_mask: out.alpha_cutoff = m->alpha_cutoff; break;
        case cgltf_alpha_mode_blend:
            if (settings_.blend_as == "alpha_test") {
                out.alpha_cutoff = 0.5f; // the cutout the importer used before ADR-2413
            } else {
                out.blend = MaterialBlendMode::Alpha; // sorted per object, not per pixel
                out.alpha_cutoff = 0.0f;
            }
            break;
        default: out.alpha_cutoff = 0.0f; break;
        }
        if (m->has_pbr_metallic_roughness) {
            const auto& pbr = m->pbr_metallic_roughness;
            out.base_color = {pbr.base_color_factor[0], pbr.base_color_factor[1], pbr.base_color_factor[2], pbr.base_color_factor[3]};
            out.metallic = pbr.metallic_factor;
            out.roughness = pbr.roughness_factor;
            out.base_color_texture = texture(pbr.base_color_texture, true, "baseColor", out.alpha_cutoff);
            // A separate occlusion image is merged into this one by occlusion() below.
            if (!separate_occlusion(*m)) out.metallic_roughness_texture = texture(pbr.metallic_roughness_texture, false, "metallicRoughness");
        } else {
            out.metallic = 0.0f;
            out.roughness = 0.5f;
            if (m->has_pbr_specular_glossiness) warn(out.name + ": KHR_materials_pbrSpecularGlossiness approximated by defaults");
        }
        occlusion(m->occlusion_texture, m->has_pbr_metallic_roughness ? &m->pbr_metallic_roughness.metallic_roughness_texture : nullptr,
                  out);
        out.normal_texture = texture(m->normal_texture, false, "normal");
        out.normal_scale = m->normal_texture.texture ? m->normal_texture.scale : 1.0f;
        out.emissive = {m->emissive_factor[0], m->emissive_factor[1], m->emissive_factor[2], 1.0f};
        out.emissive_texture = texture(m->emissive_texture, true, "emissive");
        if (out.emissive_texture >= 0 && out.emissive.r == 0 && out.emissive.g == 0 && out.emissive.b == 0)
            warn(out.name + ": emissive texture with zero emissiveFactor has no effect");
        out.emissive_strength = m->has_emissive_strength ? m->emissive_strength.emissive_strength : 1.0f;
        if (m->has_clearcoat) {
            const auto& cc = m->clearcoat;
            out.clearcoat = std::clamp(cc.clearcoat_factor, 0.0f, 1.0f);
            out.clearcoat_roughness = std::clamp(cc.clearcoat_roughness_factor, 0.0f, 1.0f);
            if (cc.clearcoat_texture.texture || cc.clearcoat_roughness_texture.texture || cc.clearcoat_normal_texture.texture)
                warn(out.name + ": KHR_materials_clearcoat textures are ignored (the coat uses its factors)");
        }
        if (m->has_sheen) {
            const auto& sh = m->sheen;
            for (int i = 0; i < 3; ++i) out.sheen_color[i] = std::isfinite(sh.sheen_color_factor[i]) ? std::clamp(sh.sheen_color_factor[i], 0.0f, 1.0f) : 0.0f;
            out.sheen_roughness = std::isfinite(sh.sheen_roughness_factor) ? std::clamp(sh.sheen_roughness_factor, 0.0f, 1.0f) : 0.0f;
            if (sh.sheen_color_texture.texture || sh.sheen_roughness_texture.texture)
                warn(out.name + ": KHR_materials_sheen textures are ignored (the sheen uses its factors)");
        }
        if (m->has_anisotropy) {
            const auto& an = m->anisotropy;
            out.anisotropy = std::isfinite(an.anisotropy_strength) ? std::clamp(an.anisotropy_strength, 0.0f, 1.0f) : 0.0f;
            out.anisotropy_rotation = std::isfinite(an.anisotropy_rotation) ? an.anisotropy_rotation : 0.0f;
            if (an.anisotropy_texture.texture)
                warn(out.name + ": the KHR_materials_anisotropy texture is ignored (the anisotropy uses its factors)");
        }
        if (m->has_diffuse_transmission) {
            // Diffuse transmission (leaves, paper, thin cloth) maps onto the subsurface model as a
            // thin layer: colour = factor x colour factor, thickness = 1 - factor.
            const auto& dt = m->diffuse_transmission;
            const float f = std::isfinite(dt.diffuse_transmission_factor) ? std::clamp(dt.diffuse_transmission_factor, 0.0f, 1.0f) : 0.0f;
            for (int i = 0; i < 3; ++i) {
                const float c = dt.diffuse_transmission_color_factor[i];
                out.subsurface_color[i] = f * (std::isfinite(c) ? std::clamp(c, 0.0f, 1.0f) : 1.0f);
            }
            out.subsurface_thickness = 1.0f - f;
            if (dt.diffuse_transmission_texture.texture || dt.diffuse_transmission_color_texture.texture)
                warn(out.name + ": KHR_materials_diffuse_transmission textures are ignored (the subsurface layer uses its factors)");
        }
        out.double_sided = m->double_sided;
        out.unlit = m->unlit;
        wrinkles(*m, out);
        const auto index = static_cast<std::uint32_t>(model_.materials.size());
        model_.materials.push_back(std::move(out));
        materials_.emplace(m, index);
        return index;
    }

    // Accessors were bounds-checked by validate_accessors() before this runs. Sparse accessors are
    // applied here instead of by cgltf_accessor_unpack_floats, which in cgltf <= 1.15 advances the
    // sparse values by the base view's byteStride (CVE-2026-112019) and does not bound sparse indices
    // (CVE-2026-112018). Sparse values are tightly packed (glTF 2.0 3.6.2.3).
    static std::vector<float> unpack(const cgltf_accessor* acc) {
        const cgltf_size comps = cgltf_num_components(acc->type);
        const cgltf_size n = acc->count * comps;
        std::vector<float> out(n);
        if (!acc->is_sparse) {
            cgltf_accessor_unpack_floats(acc, out.data(), n);
            return out;
        }
        cgltf_accessor base = *acc;
        base.is_sparse = 0;
        cgltf_accessor_unpack_floats(&base, out.data(), n);
        const cgltf_accessor_sparse& sp = acc->sparse;
        cgltf_accessor indices{};
        indices.component_type = sp.indices_component_type;
        indices.type = cgltf_type_scalar;
        indices.count = sp.count;
        indices.buffer_view = sp.indices_buffer_view;
        indices.offset = sp.indices_byte_offset;
        indices.stride = cgltf_component_size(sp.indices_component_type);
        cgltf_accessor values{};
        values.component_type = acc->component_type;
        values.normalized = acc->normalized;
        values.type = acc->type;
        values.count = sp.count;
        values.buffer_view = sp.values_buffer_view;
        values.offset = sp.values_byte_offset;
        values.stride = cgltf_calc_size(acc->type, acc->component_type);
        for (cgltf_size i = 0; i < sp.count; ++i) {
            const cgltf_size target = cgltf_accessor_read_index(&indices, i);
            if (target >= acc->count) continue; // rejected by validate_accessors(); defensive
            cgltf_accessor_read_float(&values, i, out.data() + target * comps, comps);
        }
        return out;
    }

    // KHR_texture_transform (ADR-0465): Gamut model materials have one UV set and no per-texture
    // transform, so the transform is baked into the primitive's TEXCOORD_0 at import. The base
    // colour's transform wins; a different transform on another texture of the material is reported.
    const cgltf_texture_transform* material_uv_transform(const cgltf_material* m, const std::string& mesh_name) {
        if (!m) return nullptr;
        const cgltf_texture_view* views[] = {&m->pbr_metallic_roughness.base_color_texture, &m->normal_texture,
                                             &m->pbr_metallic_roughness.metallic_roughness_texture, &m->emissive_texture,
                                             &m->occlusion_texture};
        const cgltf_texture_transform* chosen = nullptr;
        bool any_texture = false;
        for (const cgltf_texture_view* view : views) {
            if (!view->texture) continue;
            static const cgltf_texture_transform identity{{0, 0}, 0, {1, 1}, false, 0};
            const cgltf_texture_transform& xf = view->has_transform ? view->transform : identity;
            if (!any_texture) {
                any_texture = true;
                chosen = &xf;
                continue;
            }
            if (!same_transform(*chosen, xf) && warned_transform_.insert(m).second)
                warn(std::format("{}: textures of material '{}' use different KHR_texture_transform values; the base "
                                 "colour's is applied to all of them", mesh_name, m->name ? m->name : "?"));
        }
        if (!chosen) return nullptr;
        if (chosen->has_texcoord && chosen->texcoord != 0)
            warn(std::format("{}: KHR_texture_transform selects TEXCOORD_{}; only TEXCOORD_0 is supported", mesh_name,
                             chosen->texcoord));
        const bool identity = chosen->offset[0] == 0 && chosen->offset[1] == 0 && chosen->rotation == 0 &&
                              chosen->scale[0] == 1 && chosen->scale[1] == 1;
        if (identity) return nullptr;
        if (!std::isfinite(chosen->offset[0]) || !std::isfinite(chosen->offset[1]) || !std::isfinite(chosen->rotation) ||
            !std::isfinite(chosen->scale[0]) || !std::isfinite(chosen->scale[1])) {
            warn(mesh_name + ": KHR_texture_transform has non-finite values; ignored");
            return nullptr;
        }
        return chosen;
    }

    static bool same_transform(const cgltf_texture_transform& a, const cgltf_texture_transform& b) {
        return a.offset[0] == b.offset[0] && a.offset[1] == b.offset[1] && a.rotation == b.rotation &&
               a.scale[0] == b.scale[0] && a.scale[1] == b.scale[1];
    }

    Result<ModelMesh> import_primitive(const cgltf_mesh& mesh, cgltf_size pi) {
        const cgltf_primitive& prim = mesh.primitives[pi];
        ModelMesh out;
        out.name = std::format("{}#{}", mesh.name ? mesh.name : "mesh", pi);
        if (prim.type != cgltf_primitive_type_triangles && prim.type != cgltf_primitive_type_triangle_strip &&
            prim.type != cgltf_primitive_type_triangle_fan) {
            warn(out.name + ": non-triangle primitive skipped");
            return out;
        }
        const cgltf_accessor *pos = nullptr, *nrm = nullptr, *uv = nullptr, *tan = nullptr, *col = nullptr;
        const cgltf_accessor *joints[2] = {nullptr, nullptr}, *weights[2] = {nullptr, nullptr};
        for (cgltf_size a = 0; a < prim.attributes_count; ++a) {
            const cgltf_attribute& attr = prim.attributes[a];
            switch (attr.type) {
            case cgltf_attribute_type_joints:
                if (attr.index < 2) joints[attr.index] = attr.data;
                else warn(std::format("{}: JOINTS_{} ignored (up to 8 influences are read, 4 kept)", out.name, attr.index));
                break;
            case cgltf_attribute_type_weights:
                if (attr.index < 2) weights[attr.index] = attr.data;
                break;
            case cgltf_attribute_type_position: pos = attr.data; break;
            case cgltf_attribute_type_normal: nrm = attr.data; break;
            case cgltf_attribute_type_tangent: tan = attr.data; break;
            case cgltf_attribute_type_texcoord:
                if (attr.index == 0) uv = attr.data;
                break;
            case cgltf_attribute_type_color:
                if (attr.index == 0) col = attr.data;
                break;
            default: break;
            }
        }
        if (!pos || pos->type != cgltf_type_vec3) {
            warn(out.name + ": primitive without vec3 POSITION skipped");
            return out;
        }
        const cgltf_size count = pos->count;
        if (count == 0) return out;
        if (count > (1u << 26)) return make_error(ErrorCode::LimitExceeded, out.name + ": too many vertices");
        auto& verts = out.data.vertices;
        verts.resize(count);
        const auto p = unpack(pos);
        for (cgltf_size i = 0; i < count; ++i) verts[i].position = {p[i * 3], p[i * 3 + 1], p[i * 3 + 2]};
        if (nrm && nrm->type == cgltf_type_vec3 && nrm->count == count) {
            const auto n = unpack(nrm);
            for (cgltf_size i = 0; i < count; ++i) verts[i].normal = {n[i * 3], n[i * 3 + 1], n[i * 3 + 2]};
        }
        bool uv_reoriented = false; // a rotated or mirrored KHR_texture_transform invalidates file tangents
        if (uv && uv->type == cgltf_type_vec2 && uv->count == count) {
            const auto t = unpack(uv);
            for (cgltf_size i = 0; i < count; ++i) verts[i].uv = {t[i * 2], t[i * 2 + 1]};
            if (const cgltf_texture_transform* xf = material_uv_transform(prim.material, out.name)) {
                for (auto& v : verts) v.uv = apply_texture_transform(*xf, v.uv);
                uv_reoriented = xf->rotation != 0.0f || xf->scale[0] * xf->scale[1] < 0.0f;
            }
        }
        // COLOR_0 (linear in glTF; float or normalized ints, RGB or RGBA) -> sRGB-encoded RGBA8.
        if (col && (col->type == cgltf_type_vec3 || col->type == cgltf_type_vec4) && col->count == count) {
            const cgltf_size comps = col->type == cgltf_type_vec4 ? 4 : 3;
            for (cgltf_size i = 0; i < count; ++i) {
                float c[4]{1, 1, 1, 1};
                cgltf_accessor_read_float(col, i, c, comps);
                for (float& v : c) v = std::isfinite(v) ? v : 1.0f;
                verts[i].color = render::pack_vertex_color({c[0], c[1], c[2], c[3]});
            }
        } else if (col) {
            warn(out.name + ": COLOR_0 must be vec3/vec4 with one entry per vertex; ignored");
        }
        const bool has_tangents = tan && tan->type == cgltf_type_vec4 && tan->count == count && !uv_reoriented;
        if (has_tangents) {
            const auto t = unpack(tan);
            for (cgltf_size i = 0; i < count; ++i) verts[i].tangent = {t[i * 4], t[i * 4 + 1], t[i * 4 + 2], t[i * 4 + 3]};
        }
        // Skin: up to two JOINTS_n/WEIGHTS_n sets, reduced to the 4 strongest normalized influences.
        if (joints[0] && weights[0]) {
            const cgltf_size sets = joints[1] && weights[1] ? 2 : 1;
            for (cgltf_size set = 0; set < sets; ++set)
                if (joints[set]->type != cgltf_type_vec4 || weights[set]->type != cgltf_type_vec4 || joints[set]->count != count ||
                    weights[set]->count != count)
                    return make_error(ErrorCode::ParseError, out.name + ": JOINTS/WEIGHTS must be vec4 with one entry per vertex");
            out.data.skin.resize(count);
            render::SkinWeightStats ws;
            for (cgltf_size i = 0; i < count; ++i) {
                std::uint32_t j[8]{};
                float w[8]{};
                for (cgltf_size set = 0; set < sets; ++set) {
                    cgltf_uint ju[4]{};
                    float wf[4]{};
                    cgltf_accessor_read_uint(joints[set], i, ju, 4);
                    cgltf_accessor_read_float(weights[set], i, wf, 4);
                    for (int k = 0; k < 4; ++k) {
                        if (ju[k] > 65535) return make_error(ErrorCode::ParseError, out.name + ": joint index out of range");
                        j[set * 4 + static_cast<cgltf_size>(k)] = ju[k];
                        w[set * 4 + static_cast<cgltf_size>(k)] = std::isfinite(wf[k]) ? std::max(wf[k], 0.0f) : 0.0f;
                    }
                }
                out.data.skin[i] = render::make_skin_vertex(j, w, sets * 4, &ws);
            }
            for (auto& msg : skin_weight_warnings(out.name, ws)) warn(std::move(msg));
        } else if (joints[0] || weights[0]) {
            warn(out.name + ": JOINTS_0 without WEIGHTS_0 (or the reverse); skin ignored");
        }
        // Morph targets: POSITION/NORMAL deltas, stored sparsely (only vertices that move).
        if (prim.targets_count > render::kMaxMorphTargets)
            return make_error(ErrorCode::LimitExceeded, out.name + ": too many morph targets");
        for (cgltf_size t = 0; t < prim.targets_count; ++t) {
            const cgltf_morph_target& mt = prim.targets[t];
            const cgltf_accessor *dp = nullptr, *dn = nullptr;
            for (cgltf_size a = 0; a < mt.attributes_count; ++a) {
                const cgltf_attribute& attr = mt.attributes[a];
                if (attr.type == cgltf_attribute_type_position) dp = attr.data;
                else if (attr.type == cgltf_attribute_type_normal) dn = attr.data;
            }
            if (dp && (dp->type != cgltf_type_vec3 || dp->count != count)) dp = nullptr;
            if (dn && (dn->type != cgltf_type_vec3 || dn->count != count)) dn = nullptr;
            render::MorphTarget target;
            target.name = t < mesh.target_names_count && mesh.target_names[t] ? mesh.target_names[t]
                                                                               : std::format("target{}", t);
            const std::vector<float> pd = dp ? unpack(dp) : std::vector<float>{};
            const std::vector<float> nd = dn ? unpack(dn) : std::vector<float>{};
            for (cgltf_size i = 0; i < count; ++i) {
                const math::Vec3 dpos = dp ? math::Vec3{pd[i * 3], pd[i * 3 + 1], pd[i * 3 + 2]} : math::Vec3{};
                const math::Vec3 dnrm = dn ? math::Vec3{nd[i * 3], nd[i * 3 + 1], nd[i * 3 + 2]} : math::Vec3{};
                const bool finite = std::isfinite(dpos.x) && std::isfinite(dpos.y) && std::isfinite(dpos.z) &&
                                    std::isfinite(dnrm.x) && std::isfinite(dnrm.y) && std::isfinite(dnrm.z);
                if (!finite) return make_error(ErrorCode::ParseError, out.name + ": non-finite morph target delta");
                if (dpos.x == 0 && dpos.y == 0 && dpos.z == 0 && dnrm.x == 0 && dnrm.y == 0 && dnrm.z == 0) continue;
                target.vertices.push_back(static_cast<std::uint32_t>(i));
                target.positions.push_back(dpos);
                if (dn) target.normals.push_back(dnrm);
            }
            out.data.morphs.push_back(std::move(target));
        }
        if (!out.data.morphs.empty()) {
            out.data.morph_weights.assign(out.data.morphs.size(), 0.0f);
            for (cgltf_size t = 0; t < mesh.weights_count && t < out.data.morph_weights.size(); ++t)
                out.data.morph_weights[t] = std::isfinite(mesh.weights[t]) ? mesh.weights[t] : 0.0f;
        }
        // Indices, converting strips/fans to lists.
        std::vector<std::uint32_t> raw;
        if (prim.indices) {
            raw.resize(prim.indices->count);
            for (cgltf_size i = 0; i < raw.size(); ++i) raw[i] = static_cast<std::uint32_t>(cgltf_accessor_read_index(prim.indices, i));
        } else {
            raw.resize(count);
            for (cgltf_size i = 0; i < count; ++i) raw[i] = static_cast<std::uint32_t>(i);
        }
        for (const std::uint32_t i : raw)
            if (i >= count) return make_error(ErrorCode::ParseError, out.name + ": index out of range");
        auto& idx = out.data.indices;
        if (prim.type == cgltf_primitive_type_triangles) {
            idx = std::move(raw);
            idx.resize(idx.size() / 3 * 3);
        } else if (prim.type == cgltf_primitive_type_triangle_strip) {
            for (std::size_t i = 2; i < raw.size(); ++i) {
                if (i % 2 == 0) idx.insert(idx.end(), {raw[i - 2], raw[i - 1], raw[i]});
                else idx.insert(idx.end(), {raw[i - 1], raw[i - 2], raw[i]});
            }
        } else {
            for (std::size_t i = 2; i < raw.size(); ++i) idx.insert(idx.end(), {raw[0], raw[i - 1], raw[i]});
        }
        if (!nrm) render::compute_normals(out.data);
        if (!has_tangents && settings_.generate_tangents) render::compute_tangents(out.data);
        out.material = material(prim.material);
        return out;
    }

    void add_node(const cgltf_node* node, std::int32_t parent, int depth) {
        if (depth > 256) {
            warn("node hierarchy deeper than 256 levels truncated");
            return;
        }
        ModelNode n;
        n.name = node->name ? node->name : std::format("node{}", node - data_->nodes);
        n.parent = parent;
        if (node->has_matrix) {
            math::Mat4 m;
            std::memcpy(&m, node->matrix, sizeof(float) * 16);
            math::decompose(m, n.translation, n.rotation, n.scale);
        } else {
            if (node->has_translation) n.translation = {node->translation[0], node->translation[1], node->translation[2]};
            if (node->has_rotation)
                n.rotation = math::normalize(math::Quat{node->rotation[0], node->rotation[1], node->rotation[2], node->rotation[3]});
            if (node->has_scale) n.scale = {node->scale[0], node->scale[1], node->scale[2]};
        }
        if (node->mesh) n.meshes = mesh_map_[static_cast<std::size_t>(node->mesh - data_->meshes)];
        if (node->skin) n.skin = static_cast<std::int32_t>(node->skin - data_->skins); // remapped in import_skins
        for (cgltf_size t = 0; t < node->weights_count && t < render::kMaxMorphTargets; ++t)
            n.morph_weights.push_back(std::isfinite(node->weights[t]) ? node->weights[t] : 0.0f);
        if (node->light && settings_.import_lights) n.light = light(node->light);
        if (node->camera && settings_.import_cameras) n.camera = camera(node->camera);
        const auto index = static_cast<std::int32_t>(model_.nodes.size());
        node_map_[node] = static_cast<std::uint32_t>(index);
        model_.nodes.push_back(std::move(n));
        for (cgltf_size c = 0; c < node->children_count; ++c) add_node(node->children[c], index, depth + 1);
    }

    // KHR_lights_punctual: photometric intensity times light_intensity_scale; the range follows
    // the import scale (the spec leaves light properties unaffected by node scale).
    std::int32_t light(const cgltf_light* l) {
        if (auto it = light_map_.find(l); it != light_map_.end()) return it->second;
        const auto fin = [](float v, float d) { return std::isfinite(v) ? v : d; };
        ModelLight out;
        out.name = l->name ? l->name : std::format("light{}", l - data_->lights);
        out.type = l->type == cgltf_light_type_directional ? ModelLight::Type::Directional
                   : l->type == cgltf_light_type_spot      ? ModelLight::Type::Spot
                                                           : ModelLight::Type::Point;
        out.color = {std::max(fin(l->color[0], 1), 0.0f), std::max(fin(l->color[1], 1), 0.0f), std::max(fin(l->color[2], 1), 0.0f), 1.0f};
        out.intensity = std::max(fin(l->intensity, 1.0f), 0.0f) * settings_.light_intensity_scale;
        out.range = std::max(fin(l->range, 0.0f), 0.0f) * settings_.scale;
        if (out.type == ModelLight::Type::Spot) {
            constexpr float kHalfPi = 1.5707963f;
            out.outer_cone = std::clamp(fin(l->spot_outer_cone_angle, 0.7853982f), 0.001f, kHalfPi);
            out.inner_cone = std::clamp(fin(l->spot_inner_cone_angle, 0.0f), 0.0f, out.outer_cone);
        }
        const auto index = static_cast<std::int32_t>(model_.lights.size());
        model_.lights.push_back(std::move(out));
        light_map_[l] = index;
        return index;
    }

    std::int32_t camera(const cgltf_camera* c) {
        if (auto it = camera_map_.find(c); it != camera_map_.end()) return it->second;
        const auto fin = [](float v, float d) { return std::isfinite(v) && v > 0.0f ? v : d; };
        ModelCamera out;
        out.name = c->name ? c->name : std::format("camera{}", c - data_->cameras);
        if (c->type == cgltf_camera_type_orthographic) {
            const auto& o = c->data.orthographic;
            out.orthographic = true;
            out.ymag = fin(o.ymag, 1.0f) * settings_.scale;
            out.aspect = fin(o.xmag, 0.0f) > 0.0f && fin(o.ymag, 0.0f) > 0.0f ? o.xmag / o.ymag : 0.0f;
            out.znear = std::max(std::isfinite(o.znear) ? o.znear : 0.0f, 0.0f) * settings_.scale;
            out.zfar = fin(o.zfar, 100.0f) * settings_.scale;
        } else {
            const auto& p = c->data.perspective;
            out.yfov = std::clamp(fin(p.yfov, 0.8f), 0.01f, 3.1f);
            out.aspect = p.has_aspect_ratio ? fin(p.aspect_ratio, 0.0f) : 0.0f;
            out.znear = fin(p.znear, 0.1f) * settings_.scale;
            out.zfar = p.has_zfar ? fin(p.zfar, 0.0f) * settings_.scale : 0.0f;
            if (out.zfar > 0.0f && out.zfar <= out.znear) out.zfar = 0.0f;
        }
        const auto index = static_cast<std::int32_t>(model_.cameras.size());
        model_.cameras.push_back(std::move(out));
        camera_map_[c] = index;
        return index;
    }

    void import_skins() {
        std::vector<std::int32_t> remap(data_->skins_count, -1);
        for (cgltf_size si = 0; si < data_->skins_count; ++si) {
            const cgltf_skin& src = data_->skins[si];
            ModelSkin skin;
            skin.name = src.name ? src.name : std::format("skin{}", si);
            bool ok = src.joints_count > 0 && src.joints_count <= 65535;
            for (cgltf_size j = 0; ok && j < src.joints_count; ++j) {
                const auto it = node_map_.find(src.joints[j]);
                if (it == node_map_.end()) ok = false;
                else skin.joints.push_back(it->second);
            }
            const cgltf_accessor* ibm = src.inverse_bind_matrices;
            if (ok && ibm && (ibm->type != cgltf_type_mat4 || ibm->count < src.joints_count)) ok = false;
            if (!ok) {
                warn(skin.name + ": joints are not part of the imported scene or inverse bind matrices are invalid; skin dropped");
                continue;
            }
            skin.inverse_bind.resize(skin.joints.size());
            if (ibm) {
                for (cgltf_size j = 0; j < skin.joints.size(); ++j)
                    cgltf_accessor_read_float(ibm, j, &skin.inverse_bind[j].c[0].x, 16);
            }
            remap[si] = static_cast<std::int32_t>(model_.skins.size());
            model_.skins.push_back(std::move(skin));
        }
        for (ModelNode& n : model_.nodes) {
            if (n.skin < 0) continue;
            n.skin = remap[static_cast<std::size_t>(n.skin)];
            if (n.skin < 0) continue;
            // Joint indices beyond the skin would read past the palette: drop the skin instead.
            const std::size_t joints = model_.skins[static_cast<std::size_t>(n.skin)].joints.size();
            for (const std::uint32_t mi : n.meshes)
                for (const render::SkinVertex& v : model_.meshes[mi].data.skin)
                    for (const std::uint16_t j : v.joints)
                        if (j >= joints) n.skin = -1;
            if (n.skin < 0) warn(n.name + ": vertex joint indices exceed the skin's joint count; rendered unskinned");
        }
    }

    void import_animations() {
        std::set<std::string> names;
        for (cgltf_size ai = 0; ai < data_->animations_count; ++ai) {
            const cgltf_animation& src = data_->animations[ai];
            animation::Clip clip;
            clip.name = src.name && *src.name ? src.name : std::format("animation{}", ai);
            while (!names.insert(clip.name).second) clip.name += "_";
            bool warned_weights = false;
            for (cgltf_size ci = 0; ci < src.channels_count; ++ci) {
                const cgltf_animation_channel& ch = src.channels[ci];
                if (!ch.target_node || !ch.sampler || !ch.sampler->input || !ch.sampler->output) continue;
                const auto it = node_map_.find(ch.target_node);
                if (it == node_map_.end()) continue;
                animation::Channel out;
                out.node = it->second;
                switch (ch.target_path) {
                case cgltf_animation_path_type_translation: out.path = animation::Path::Translation; break;
                case cgltf_animation_path_type_rotation: out.path = animation::Path::Rotation; break;
                case cgltf_animation_path_type_scale: out.path = animation::Path::Scale; break;
                case cgltf_animation_path_type_weights: out.path = animation::Path::Weights; break;
                default:
                    if (!warned_weights) warn(clip.name + ": unsupported animation channel path; skipped");
                    warned_weights = true;
                    continue;
                }
                switch (ch.sampler->interpolation) {
                case cgltf_interpolation_type_step: out.interpolation = animation::Interpolation::Step; break;
                case cgltf_interpolation_type_cubic_spline: out.interpolation = animation::Interpolation::CubicSpline; break;
                default: out.interpolation = animation::Interpolation::Linear; break;
                }
                out.times = unpack(ch.sampler->input);
                out.values = unpack(ch.sampler->output);
                if (out.path == animation::Path::Weights && !out.times.empty()) {
                    // One scalar per morph target per key (x3 for cubic tangents).
                    const std::size_t per = out.times.size() * (out.interpolation == animation::Interpolation::CubicSpline ? 3 : 1);
                    const cgltf_mesh* m = ch.target_node->mesh;
                    const std::size_t targets = m && m->primitives_count ? m->primitives[0].targets_count : 0;
                    if (targets == 0 || ch.sampler->output->type != cgltf_type_scalar || out.values.size() != per * targets) {
                        warn(std::format("{}: channel {} morph weights do not match the node's targets; skipped", clip.name, ci));
                        continue;
                    }
                    out.width = static_cast<std::uint32_t>(targets);
                }
                if (out.times.empty() || (out.path != animation::Path::Weights &&
                                          cgltf_num_components(ch.sampler->output->type) != out.components())) {
                    warn(std::format("{}: channel {} has invalid sampler data; skipped", clip.name, ci));
                    continue;
                }
                const ModelNode& node = model_.nodes[out.node];
                if (node.parent < 0 && (out.path == animation::Path::Translation || out.path == animation::Path::Scale) &&
                    settings_.scale != 1.0f)
                    for (float& v : out.values) v *= settings_.scale; // root nodes carry the import scale
                if (out.path == animation::Path::Rotation && out.interpolation != animation::Interpolation::CubicSpline) {
                    for (std::size_t k = 0; k + 3 < out.values.size(); k += 4) {
                        const math::Quat q = math::normalize(math::Quat{out.values[k], out.values[k + 1], out.values[k + 2], out.values[k + 3]});
                        out.values[k] = q.x, out.values[k + 1] = q.y, out.values[k + 2] = q.z, out.values[k + 3] = q.w;
                    }
                }
                if (auto st = animation::validate(animation::Clip{.name = clip.name, .duration = 0, .channels = {out}}, model_.nodes.size());
                    !st) {
                    warn(std::format("{}: channel {}: {}; skipped", clip.name, ci, st.error().message));
                    continue;
                }
                clip.duration = std::max(clip.duration, out.times.back());
                if (settings_.keyframe_reduction)
                    (void)animation::reduce_keyframes(out, {.rotation_degrees = settings_.keyframe_rotation_error,
                                                            .relative = settings_.keyframe_error});
                clip.channels.push_back(std::move(out));
            }
            if (clip.channels.empty()) {
                warn(clip.name + ": no supported channels; animation skipped");
                continue;
            }
            model_.animations.push_back(std::move(clip));
        }
    }

    const fs::Path& path_;
    const ModelImportSettings& settings_;
    cgltf_options& options_;
    ReadContext& ctx_;
    ImportResult& result_;
    cgltf_data* data_{nullptr};
    CookedModel model_;
    std::vector<std::vector<std::uint32_t>> mesh_map_;
    std::vector<std::vector<AuthoredLod>> lod_chains_; // per glTF mesh: its MSFT_lod levels (ADR-1369)
    std::vector<std::int32_t> pose_net_of_;                 // per glTF mesh: network index, -1 none, -2 unread
    std::vector<std::vector<std::uint32_t>> pose_vertex_maps_; // per network: glTF vertex -> position
    std::vector<bool> lod_level_mesh_;                 // per glTF mesh: only an MSFT_lod level
    std::map<std::tuple<const cgltf_image*, bool, float>, std::int32_t> textures_;
    std::map<std::pair<const cgltf_image*, const cgltf_image*>, std::int32_t> orm_textures_; // (occlusion, metallic-roughness)
    std::map<const cgltf_material*, std::uint32_t> materials_;
    std::map<const cgltf_node*, std::uint32_t> node_map_;
    std::map<const cgltf_light*, std::int32_t> light_map_;
    std::map<const cgltf_camera*, std::int32_t> camera_map_;
    std::int32_t default_material_{-1};
    std::set<const cgltf_material*> warned_transform_;
};

} // namespace

namespace {

// cgltf decodes a base64 `data:` buffer into an allocation of the declared byteLength before it
// looks at the payload, so a tiny data URI with a huge byteLength asked malloc for up to 8 EiB
// (found by the glTF libFuzzer target, ADR-2497). A data URI can only hold 3 bytes per 4
// characters, so a byteLength above that is rejected before any buffer is loaded.
Result<void> check_data_uri_sizes(const cgltf_data& data) {
    for (cgltf_size i = 0; i < data.buffers_count; ++i) {
        const cgltf_buffer& b = data.buffers[i];
        if (!b.uri || std::strncmp(b.uri, "data:", 5) != 0) continue;
        const char* comma = std::strchr(b.uri, ',');
        if (!comma) continue; // cgltf rejects it as unknown format
        const std::uint64_t chars = std::strlen(comma + 1);
        const std::uint64_t capacity = chars / 4 * 3 + (chars % 4) * 3 / 4;
        if (b.size > capacity)
            return make_error(ErrorCode::ParseError,
                              std::format("buffer {}: byteLength {} is larger than its data URI holds ({} bytes)", i, b.size,
                                          capacity));
    }
    return {};
}

Result<CookedModel> import_gltf_bytes(std::span<const std::uint8_t> bytes, const fs::Path& path,
                                      const ModelImportSettings& settings, ReadContext& ctx, ImportResult& res) {
    cgltf_options options{};
    options.file.read = sandboxed_read;
    options.file.release = sandboxed_release;
    options.file.user_data = &ctx;
    DataGuard guard;
    cgltf_result r = cgltf_parse(&options, bytes.data(), bytes.size(), &guard.data);
    if (r != cgltf_result_success)
        return make_error(ErrorCode::ParseError, std::format("{}: {}", path.filename().string(), result_name(r)));
    if (auto sized = check_data_uri_sizes(*guard.data); !sized)
        return make_error(ErrorCode::ParseError, std::format("{}: {}", path.filename().string(), sized.error().message));
    const std::string path_s = path.string();
    r = cgltf_load_buffers(&options, guard.data, path_s.c_str());
    if (r != cgltf_result_success)
        return make_error(ErrorCode::ParseError, std::format("{}: loading buffers failed: {} {}", path.filename().string(),
                                                             result_name(r), ctx.error));
    if (auto decoded = decode_meshopt(*guard.data); !decoded)
        return make_error(ErrorCode::ParseError, std::format("{}: {}", path.filename().string(), decoded.error().message));
    if (auto decoded = decode_draco(guard); !decoded)
        return make_error(ErrorCode::ParseError, std::format("{}: {}", path.filename().string(), decoded.error().message));
    if (auto checked = validate_accessors(*guard.data); !checked)
        return make_error(ErrorCode::ParseError, std::format("{}: validation failed: {}", path.filename().string(),
                                                             checked.error().message));
    r = cgltf_validate(guard.data);
    if (r != cgltf_result_success)
        return make_error(ErrorCode::ParseError, std::format("{}: validation failed: {}", path.filename().string(), result_name(r)));
    for (cgltf_size i = 0; i < guard.data->extensions_required_count; ++i) {
        const std::string_view ext = guard.data->extensions_required[i];
        // KHR_mesh_quantization: every attribute and sparse morph delta is decoded through
        // cgltf_accessor_read_float / unpack_floats, which dequantise normalised integers.
        // EXT/KHR_meshopt_compression: decoded by decode_meshopt(). KHR_draco_mesh_compression:
        // decoded by decode_draco(). KHR_texture_transform: baked into TEXCOORD_0 per primitive
        // by import_primitive(). EXT_texture_webp and KHR_texture_basisu:
        // render::decode_image reads WebP and KTX2 (image_of()).
        if (ext != "KHR_materials_emissive_strength" && ext != "KHR_materials_unlit" && ext != "KHR_mesh_quantization" &&
            ext != "EXT_meshopt_compression" && ext != "KHR_meshopt_compression" && ext != "KHR_texture_transform" &&
            ext != "KHR_draco_mesh_compression" && ext != "EXT_texture_webp" &&
            ext != "KHR_texture_basisu")
            res.warnings.push_back(std::format("required extension {} is not supported", ext));
    }
    GltfImporter importer(path, settings, options, ctx, res);
    return importer.run(guard.data);
}

} // namespace

Result<CookedModel> import_gltf(const fs::Path& path, const ModelImportSettings& settings, const fs::Path& sandbox_root,
                                ImportResult* result) {
    ImportResult local;
    ImportResult& res = result ? *result : local;
    std::vector<fs::Path> deps;
    ReadContext ctx{sandbox_root, &deps, {}};
    auto bytes = fs::read_binary(path, 1ull << 31);
    if (!bytes) return std::move(bytes).error();
    auto model = import_gltf_bytes(*bytes, path, settings, ctx, res);
    if (model)
        if (auto m = apply_import_skeleton_migrations(*model, settings, path, sandbox_root, deps); !m) return std::move(m).error();
    if (model)
        if (auto c = apply_import_correctives(*model, settings); !c) return std::move(c).error();
    if (model)
        if (auto c = apply_import_clips(*model, settings.clips); !c) return std::move(c).error();
    std::sort(deps.begin(), deps.end());
    deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
    res.dependencies = std::move(deps);
    return model;
}

Result<CookedModel> import_gltf_memory(std::span<const std::uint8_t> bytes, std::string_view name,
                                       const ModelImportSettings& settings, ImportResult* result) {
    ImportResult local;
    ImportResult& res = result ? *result : local;
    ReadContext ctx{{}, nullptr, {}, true};
    if (!settings.skeleton_migrations.empty()) res.warnings.push_back("skeleton migrations need a file import; skipped");
    // A .glb's binary chunk is read in place, so the accessor alignment validate_accessors()
    // requires is only meaningful when the bytes start aligned; copy them when they do not.
    std::vector<std::uint8_t> aligned;
    if (reinterpret_cast<std::uintptr_t>(bytes.data()) % 8 != 0) {
        aligned.assign(bytes.begin(), bytes.end());
        bytes = aligned;
    }
    auto model = import_gltf_bytes(bytes, utf8_path(name), settings, ctx, res);
    if (model)
        if (auto c = apply_import_correctives(*model, settings); !c) return std::move(c).error();
    if (model)
        if (auto c = apply_import_clips(*model, settings.clips); !c) return std::move(c).error();
    return model;
}

} // namespace gamut::assets
