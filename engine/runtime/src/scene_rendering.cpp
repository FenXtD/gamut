// SPDX-License-Identifier: Apache-2.0
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/core/jobs.hpp"
#include "groom_rendering.hpp"
#include "gamut/render/image.hpp"
#include "gamut/render/skinning.hpp"
#include "gamut/render/texture_array.hpp"
#include "gamut/animation/body_shape.hpp"
#include "gamut/assets/pose_network.hpp"
#include "gamut/assets/correctives.hpp"
#include "gamut/render/reflection_capture.hpp"
#include "gamut/tilemap/tilemap.hpp"
#include "gamut/runtime/scene_lightmap.hpp"
#include "gamut/runtime/surface_shader.hpp"
#include "gamut/terrain/terrain.hpp"
#include "gamut/particles/particles.hpp"

#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/runtime/builtin_fonts.hpp"
#include "gamut/text/text.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/gameui/localization.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/gameplay/water.hpp"

#include <deque>
#include <unordered_map>
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <chrono>
#include <cmath>
#include <span>
#include <format>
#include <cfloat>
#include <limits>
#include <utility>

namespace gamut::runtime {


using namespace gamut::scene;

GpuAssetCache::~GpuAssetCache() { clear(); }

GroomCache& GpuAssetCache::grooms() {
    if (!grooms_) grooms_ = std::make_shared<GroomCache>();
    return *grooms_;
}

std::size_t GpuAssetCache::reload_grooms(const std::vector<std::string>& paths) {
    return grooms_ && !paths.empty() ? grooms_->reload_assets(paths) : 0;
}

std::optional<GroomLodReport> GpuAssetCache::groom_lod(const Uuid& entity) const {
    GroomLodReport r;
    if (!grooms_ || !grooms_->lod_report(entity, r)) return std::nullopt;
    return r;
}

namespace {
std::shared_ptr<text::Font> world_font(std::span<const unsigned char> data, const char* name) {
    auto f = text::Font::create({reinterpret_cast<const std::uint8_t*>(data.data()), data.size()}, name, false);
    return f ? std::move(f).value() : nullptr;
}
} // namespace

Result<const GpuAssetCache::WorldText*> GpuAssetCache::world_text(std::string_view str, bool bold, std::uint8_t align,
                                                                  float wrap_lines, std::string_view font) {
    if (!std::isfinite(wrap_lines) || wrap_lines < 0) wrap_lines = 0;
    std::string key(str);
    key.push_back('\0');
    key.push_back(bold ? 'b' : 'm');
    key.push_back(static_cast<char>('0' + std::min<std::uint8_t>(align, 2)));
    const auto wrap_px = static_cast<std::uint32_t>(std::lround(std::min(wrap_lines, 1000.0f) * kWorldTextLinePixels));
    key.append(std::to_string(wrap_px));
    key.push_back('\0');
    key.append(font);
    if (auto it = world_texts_.find(key); it != world_texts_.end()) {
        it->second.last_used = world_text_frame_;
        return &it->second;
    }
    auto& stack = bold ? world_font_bold_ : world_font_medium_;
    if (!stack) {
        stack = std::make_shared<text::FontStack>();
        if (bold) {
            stack->add(world_font(detail::inter_Bold(), "Inter Bold"));
            stack->add(world_font(detail::inter_Bold_latin_ext(), "Inter Bold Latin Extended"));
            stack->add(world_font(detail::inter_Bold_cyrillic(), "Inter Bold Cyrillic"));
            stack->add(world_font(detail::inter_Bold_greek(), "Inter Bold Greek"));
            stack->add(world_font(detail::noto_Bengali_Bold(), "Noto Sans Bengali Bold"));
            stack->add(world_font(detail::noto_Arabic_Bold(), "Noto Sans Arabic Bold"));
        } else {
            stack->add(world_font(detail::inter_Medium(), "Inter Medium"));
            stack->add(world_font(detail::inter_Medium_latin_ext(), "Inter Medium Latin Extended"));
            stack->add(world_font(detail::inter_Medium_cyrillic(), "Inter Medium Cyrillic"));
            stack->add(world_font(detail::inter_Medium_greek(), "Inter Medium Greek"));
            stack->add(world_font(detail::noto_Bengali_Medium(), "Noto Sans Bengali Medium"));
            stack->add(world_font(detail::noto_Arabic_Medium(), "Noto Sans Arabic Medium"));
        }
    }
    if (stack->empty()) return make_error(ErrorCode::DeviceError, "built-in fonts failed to load");
    text::FontStack* use = stack.get();
    if (!font.empty()) {
        // A project font first, with the built-in faces behind it for glyphs it lacks (ADR-0426).
        std::string fkey(font);
        fkey.push_back('\0');
        fkey.push_back(bold ? 'b' : 'm');
        auto fit = world_font_custom_.find(fkey);
        if (fit == world_font_custom_.end()) {
            auto custom = std::make_shared<text::FontStack>();
            if (db_) {
                if (auto path = fs::resolve_under(db_->assets_dir(), font)) {
                    if (auto bytes = fs::read_binary(*path, 64ull << 20)) {
                        auto face = text::Font::create({reinterpret_cast<const std::uint8_t*>(bytes->data()), bytes->size()},
                                                       std::string(font));
                        if (face) {
                            custom->add(std::move(face).value());
                            for (const auto& f : stack->faces()) custom->add(f);
                        } else {
                            GAMUT_LOG_WARN("runtime", "TextRender font '{}': {}", font, face.error().message);
                        }
                    }
                }
            }
            if (custom->empty()) GAMUT_LOG_WARN("runtime", "TextRender font '{}' could not be loaded; using the built-in font", font);
            fit = world_font_custom_.emplace(std::move(fkey), std::move(custom)).first;
        }
        if (!fit->second->empty()) use = fit->second.get();
    }
    // A typed "\n" (backslash, n) is a line break too, since the Inspector edits one line.
    std::string shaped;
    shaped.reserve(str.size());
    for (std::size_t i = 0; i < str.size(); ++i) {
        if (str[i] == '\\' && i + 1 < str.size() && str[i + 1] == 'n') {
            shaped.push_back('\n');
            ++i;
        } else {
            shaped.push_back(str[i]);
        }
    }
    // Characters no bundled or project face covers come from installed fonts (ADR-0498).
    if (auto system = text::SystemFonts::shared()) use->extend_from_system(shaped, *system);
    text::LayoutOptions lo;
    lo.size = kWorldTextLinePixels;
    lo.wrap_width = static_cast<float>(wrap_px);
    // Too wide or tall for one texture: draw at fewer pixels per line rather than cut it off.
    {
        const text::Layout probe = text::layout_text(*use, shaped, lo);
        const float extent = std::max(probe.width(), probe.height()) + 2.0f * kWorldTextPadding;
        const auto cap = static_cast<float>(kWorldTextMaxPixels);
        if (extent > cap) {
            const float k = std::max(cap / extent * 0.98f, 4.0f / kWorldTextLinePixels);
            lo.size = std::max(4.0f, std::floor(kWorldTextLinePixels * k));
            lo.wrap_width = static_cast<float>(wrap_px) * (lo.size / kWorldTextLinePixels);
        }
    }
    const auto ta = align == 0 ? text::TextAlign::Left : align == 2 ? text::TextAlign::Right : text::TextAlign::Center;
    const text::TextBitmap bmp = text::rasterize_text(*use, shaped, lo, ta, kWorldTextPadding, kWorldTextMaxPixels);
    if (bmp.empty()) return make_error(ErrorCode::InvalidArgument, "nothing to draw");
    render::Image img;
    img.width = bmp.width;
    img.height = bmp.height;
    img.pixels.resize(static_cast<std::size_t>(bmp.width) * bmp.height * 4);
    for (std::size_t i = 0; i < bmp.coverage.size(); ++i) {
        img.pixels[i * 4 + 0] = img.pixels[i * 4 + 1] = img.pixels[i * 4 + 2] = 255;
        img.pixels[i * 4 + 3] = bmp.coverage[i];
    }
    render::TextureOptions opt;
    opt.name = "world_text";
    auto tex = ctx_->create_texture(img, opt);
    if (!tex) return std::move(tex).error();
    WorldText& wt = world_texts_[key];
    wt = {*tex, bmp.width, bmp.height, bmp.lines, world_text_frame_, lo.size};
    return &wt;
}

void GpuAssetCache::trim_world_text() {
    ++world_text_frame_;
    for (auto it = world_texts_.begin(); it != world_texts_.end();) {
        if (world_text_frame_ - it->second.last_used > kWorldTextKeepFrames) {
            ctx_->device().destroy(it->second.texture);
            it = world_texts_.erase(it);
        } else {
            ++it;
        }
    }
}

struct GpuAssetCache::ImpostorBakeJob {
    render::MeshData mesh;
    render::Image texture;
    render::ImpostorLook look;
    render::ImpostorBakeSettings settings;
    Result<render::ImpostorAtlas> result{Error{ErrorCode::InvalidArgument, "impostor bake did not run"}};
    jobs::Counter counter;
};

void GpuAssetCache::clear() {
    if (grooms_) grooms_->clear(*ctx_);
    for (auto& [key, wt] : world_texts_) ctx_->device().destroy(wt.texture);
    world_texts_.clear();
    if (loader_) loader_->forget_all();
    // The embedded-texture registry stays: its keys are deterministic and late results must be recognised.
    resident_.clear();
    stream_.clear();
    model_hints_.clear();
    material_textures_.clear();
    residency_stats_.resident_bytes = 0;
    for (auto& [id, tex] : textures_) ctx_->device().destroy(tex);
    textures_.clear();
    nearest_.clear();
    environments_.clear();
    environment_errors_.clear();
    environment_suns_.clear();
    cookies_.clear();
    atmosphere_.reset();
    probes_.clear();
    irradiance_.clear();
    probe_renderer_.reset();
    drop_morphed(nullptr);
    drop_crowd(nullptr);
    for (auto& [id, model] : models_) {
        for (auto& m : model->meshes) ctx_->destroy(m);
        for (auto& t : model->textures) ctx_->device().destroy(t);
    }
    models_.clear();
    for (auto& [name, mesh] : primitives_) ctx_->destroy(mesh);
    primitives_.clear();
    evict_lightmaps();
    for (auto& [id, entry] : procedural_)
        if (entry.mesh.valid()) ctx_->destroy(entry.mesh);
    procedural_.clear();
    evict_shaders();
    if (terrain_shader_ && *terrain_shader_) ctx_->device().destroy(**terrain_shader_);
    terrain_shader_.reset();
    for (auto& [key, tg] : terrain_gpu_) destroy_terrain_gpu(tg);
    terrain_gpu_.clear();
    if (eye_shader_ && *eye_shader_) ctx_->device().destroy(**eye_shader_);
    eye_shader_.reset();
    if (wrinkle_shader_ && *wrinkle_shader_) ctx_->device().destroy(**wrinkle_shader_);
    wrinkle_shader_.reset();
    for (auto& [key, imp] : impostors_) {
        if (imp.quad.valid()) ctx_->destroy(imp.quad);
        if (imp.albedo) ctx_->device().destroy(imp.albedo);
        if (imp.normal) ctx_->device().destroy(imp.normal);
    }
    impostors_.clear();
    if (impostor_shader_ && *impostor_shader_) {
        ctx_->device().destroy((*impostor_shader_)->fragment);
        if ((*impostor_shader_)->vertex)
            for (auto sh : (*impostor_shader_)->vertex->shaders)
                if (sh) ctx_->device().destroy(sh);
    }
    impostor_shader_.reset();
}

void GpuAssetCache::rebind(render::GpuContext& ctx) {
    wait_loads(); // decodes in flight finish before their records are forgotten
    clear();
    materials_.clear();
    ctx_ = &ctx;
}

void GpuAssetCache::evict(const Uuid& uuid) {
    // Materials hold texture handles: any eviction may invalidate them, and they are cheap to rebuild.
    materials_.clear();
    nearest_.erase(uuid);
    if (const auto it = resident_.find(uuid); it != resident_.end()) {
        residency_stats_.resident_bytes -= it->second.bytes;
        resident_.erase(it);
    }
    if (const auto it = stream_.find(uuid); it != stream_.end()) {
        it->second.levels = 0; // footprints stay: the next upload starts at the level they need
        it->second.level = 0;
        it->second.pending = -1;
        it->second.tail_bytes.clear();
    }
    if (loader_) loader_->forget(uuid); // a reload in flight is discarded; the next request re-reads
    environments_.erase(uuid);
    environment_errors_.erase(uuid);
    cookies_.erase(uuid); // the next request reads it again under a new version
    if (const auto it = textures_.find(uuid); it != textures_.end()) {
        ctx_->device().destroy(it->second);
        textures_.erase(it);
    }
    drop_morphed(&uuid);
    drop_crowd(&uuid);
    if (const auto it = models_.find(uuid); it != models_.end()) {
        forget_model_streams(*it->second, uuid);
        for (auto& m : it->second->meshes) ctx_->destroy(m);
        for (auto& t : it->second->textures) ctx_->device().destroy(t);
        models_.erase(it);
    }
}

void GpuAssetCache::drop_crowd(const Uuid* model) {
    for (auto it = crowd_.begin(); it != crowd_.end();) {
        if (model && it->first.model != *model) {
            ++it;
            continue;
        }
        if (it->second->buffer) ctx_->device().destroy(it->second->buffer);
        it = crowd_.erase(it);
    }
}

std::size_t GpuAssetCache::crowd_clip_count() const noexcept {
    std::size_t n = 0;
    for (const auto& [key, c] : crowd_) n += c->failed ? 0 : 1;
    return n;
}

std::size_t GpuAssetCache::crowd_bytes() const noexcept {
    std::size_t n = 0;
    for (const auto& [key, c] : crowd_) n += c->failed ? 0 : c->bake.bytes();
    return n;
}

const GpuAssetCache::CrowdClip* GpuAssetCache::crowd_clip(const Uuid& model_id, const GpuModel& model, std::uint32_t skin,
                                                          std::string_view clip) {
    CrowdKey key{model_id, skin, std::string(clip)};
    auto& slot = crowd_[key];
    if (slot && slot->model != &model) { // the model was reloaded under the same id
        if (slot->buffer) ctx_->device().destroy(slot->buffer);
        slot.reset();
    }
    if (slot) return slot->failed ? nullptr : slot.get();
    slot = std::make_unique<CrowdClip>();
    CrowdClip& c = *slot;
    c.model = &model;
    const auto fail = [&](std::string_view why) -> const CrowdClip* {
        c.failed = true;
        GAMUT_LOG_WARN("runtime", "crowd: model {} skin {} clip '{}': {}", model_id.to_string(), skin, clip, why);
        return nullptr;
    };
    const assets::CookedModel& cpu = model.cpu;
    if (skin >= cpu.skins.size()) return fail("the model has no such skin");
    const assets::ModelSkin& ms = cpu.skins[skin];
    // Meshes the skin deforms, and the union of their per-joint bounds.
    std::vector<math::Aabb> joint_bounds(ms.joints.size());
    for (const assets::ModelNode& n : cpu.nodes) {
        if (n.skin != static_cast<std::int32_t>(skin)) continue;
        for (const std::uint32_t mi : n.meshes) {
            if (mi >= model.meshes.size() || model.max_joint[mi] < 0) continue;
            if (std::find(c.meshes.begin(), c.meshes.end(), mi) == c.meshes.end()) c.meshes.push_back(mi);
            const auto& jb = model.joint_bounds[mi];
            for (std::size_t j = 0; j < jb.size() && j < joint_bounds.size(); ++j)
                if (jb[j].valid()) {
                    joint_bounds[j].expand(jb[j].min);
                    joint_bounds[j].expand(jb[j].max);
                }
        }
    }
    if (c.meshes.empty()) return fail("no mesh is skinned by the skin");
    std::span<const animation::Clip> clips;
    for (const animation::Clip& a : cpu.animations)
        if (!clip.empty() && a.name == clip) {
            clips = std::span<const animation::Clip>(&a, 1);
            break;
        }
    if (!clip.empty() && clips.empty()) GAMUT_LOG_WARN("runtime", "crowd: model {} has no clip '{}'; drawing the bind pose", model_id.to_string(), clip);
    animation::CrowdBakeInput in;
    in.nodes = model.skeleton;
    in.clips = clips;
    in.joints = ms.joints;
    in.inverse_bind = ms.inverse_bind;
    in.joint_bounds = joint_bounds;
    auto bake = animation::bake_crowd(in);
    if (!bake) return fail(bake.error().message);
    c.bake = std::move(*bake);
    const std::size_t bytes = c.bake.bytes();
    if (bytes > std::numeric_limits<std::uint32_t>::max()) return fail("bake too large");
    auto buf = ctx_->device().create_buffer({std::format("crowd_{}_{}", model_id.to_string(), clip), static_cast<std::uint32_t>(bytes),
                                             rhi::BufferUsageStorageRead});
    if (!buf) return fail(buf.error().message);
    c.buffer = *buf;
    auto cmd = ctx_->device().begin_commands();
    cmd.upload_buffer(c.buffer, 0, {reinterpret_cast<const std::uint8_t*>(c.bake.matrices.data()), bytes});
    cmd.submit();
    return &c;
}

Result<render::Image> load_cookie_image(assets::AssetDatabase& db, const Uuid& texture) {
    auto cooked = db.load_texture(texture);
    if (!cooked) return std::move(cooked).error();
    if (cooked->mips.empty()) return make_error(ErrorCode::ParseError, "texture has no levels");
    // The smallest level that still has at least SceneRenderer::kCookieSize pixels on its long side.
    std::size_t level = 0;
    while (level + 1 < cooked->mips.size() &&
           std::max(cooked->mips[level + 1].width, cooked->mips[level + 1].height) >= render::SceneRenderer::kCookieSize)
        ++level;
    auto img = assets::rgba8_level(*cooked, level);
    if (!img) return std::move(img).error();
    if (!cooked->srgb) { // linear data textures (masks) store the value itself: encode it as sRGB
        for (std::size_t i = 0; i < img->pixels.size(); ++i) {
            if (i % 4 == 3) continue;
            const float v = math::linear_to_srgb(static_cast<float>(img->pixels[i]) / 255.0f);
            img->pixels[i] = static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
        }
    }
    return img;
}

const GpuAssetCache::CookieImage* GpuAssetCache::cookie(const Uuid& texture) {
    if (texture.is_nil()) return nullptr;
    if (const auto it = cookies_.find(texture); it != cookies_.end()) return it->second ? &*it->second : nullptr;
    auto& slot = cookies_[texture];
    if (!db_) return nullptr;
    auto img = load_cookie_image(*db_, texture);
    if (!img) {
        GAMUT_LOG_WARN("runtime", "light cookie {}: {}", texture.to_string(), img.error().message);
        return nullptr;
    }
    CookieImage c;
    c.image = std::move(*img);
    c.key = UuidHash{}(texture) | 1u; // never 0 (0 = no cookie)
    c.version = ++cookie_versions_;
    slot = std::move(c);
    return &*slot;
}

assets::VariantFilter GpuAssetCache::variant_filter() const {
    // Snapshot of what this device samples, so loader threads never query the device. Only the
    // variant upload_cooked_texture would pick is decoded; with compressed uploads off nothing
    // matches and every variant is kept (they are decoded on the CPU).
    if (!ctx_ || !allow_compressed_) return {};
    std::array<bool, 2 * 8> ok{};
    for (std::uint8_t c = 1; c < 8; ++c) {
        const auto codec = static_cast<assets::TextureCodec>(c);
        if (!assets::parse_texture_codec(assets::to_string(codec))) continue;
        for (const bool srgb : {false, true})
            ok[std::size_t{c} * 2 + (srgb ? 1 : 0)] = ctx_->device().supports_format(assets::codec_format(codec, srgb), rhi::TextureUsageSampled);
    }
    return [ok](assets::TextureCodec codec, bool srgb) {
        const std::size_t i = std::size_t{static_cast<std::uint8_t>(codec)} * 2 + (srgb ? 1 : 0);
        return i < ok.size() && ok[i];
    };
}

Result<rhi::TextureHandle> upload_cooked_texture(render::GpuContext& ctx, const assets::CookedTexture& texture, bool allow_compressed,
                                                 std::optional<assets::TextureCodec>* chosen, std::uint32_t base_level) {
    if (chosen) chosen->reset();
    render::TextureOptions opt;
    opt.srgb = texture.srgb;
    opt.name = texture.name;
    const std::size_t base = texture.mips.empty() ? 0 : std::min<std::size_t>(base_level, texture.mips.size() - 1);
    if (allow_compressed && !texture.mips.empty()) {
        for (const auto& variant : texture.compressed) {
            const rhi::Format format = assets::codec_format(variant.codec, texture.srgb);
            if (variant.levels.size() != texture.mips.size() || !ctx.device().supports_format(format, rhi::TextureUsageSampled)) continue;
            const std::span<const std::vector<std::uint8_t>> levels = std::span(variant.levels).subspan(base);
            auto tex = ctx.create_compressed_texture(format, texture.mips[base].width, texture.mips[base].height, levels, opt);
            if (!tex) continue; // fall through to the next variant / RGBA8
            if (chosen) *chosen = variant.codec;
            return tex;
        }
    }
    if (texture.has_rgba8() || texture.mips.empty()) return ctx.create_texture_mips(std::span(texture.mips).subspan(base), opt);
    // A mobile export keeps the large levels only as ASTC; a device that cannot sample them
    // (or allow_compressed off) gets a CPU decode, so the texture still renders, just slower to load.
    std::vector<render::Image> decoded;
    decoded.reserve(texture.mips.size() - base);
    for (std::size_t i = base; i < texture.mips.size(); ++i) {
        auto img = assets::rgba8_level(texture, i);
        if (!img) return std::move(img).error();
        decoded.push_back(std::move(*img));
    }
    return ctx.create_texture_mips(decoded, opt);
}

namespace {
// Bytes uploaded for each starting level (index levels = 0), matching assets::upload_bytes().
std::vector<std::size_t> texture_tail_bytes(const assets::CookedTexture& t) {
    const std::size_t n = t.mips.size();
    std::vector<std::size_t> tail(n + 1, 0);
    const bool compressed = !t.compressed.empty() && t.compressed.front().levels.size() == n;
    for (std::size_t i = n; i-- > 0;)
        tail[i] = tail[i + 1] + (compressed ? t.compressed.front().levels[i].size() : t.mips[i].pixels.size());
    return tail;
}
} // namespace

float projected_pixels(const render::Camera3D& camera, const math::Aabb& world_bounds, std::uint32_t screen_height) noexcept {
    if (!world_bounds.valid()) return 0.0f;
    const float radius = math::length(world_bounds.extents());
    const float distance = std::max(math::length(world_bounds.center() - camera.position) - radius, std::max(camera.z_near, 1e-3f));
    const float tan_half = std::tan(std::clamp(camera.fov_y, 1e-3f, 3.1f) * 0.5f);
    return 2.0f * radius * static_cast<float>(screen_height) / (2.0f * distance * tan_half);
}

void GpuAssetCache::note_footprint(const Uuid& texture, float pixels) {
    if (!residency_settings_.mip_streaming || texture.is_nil() || !(pixels > 0.0f)) return;
    Streamed& s = stream_[texture];
    if (s.seen_frame != residency_stats_.frame) {
        s.seen_frame = residency_stats_.frame;
        s.seen_pixels = pixels;
    } else {
        s.seen_pixels = std::max(s.seen_pixels, pixels);
    }
}

void GpuAssetCache::note_material_footprint(const Uuid& material, float pixels) {
    if (!residency_settings_.mip_streaming) return;
    const auto refs = material_textures_.find(material);
    if (refs == material_textures_.end()) return;
    float tiling = 1.0f; // a texture repeated n times across the surface needs n times the texels
    if (const auto m = materials_.find(material); m != materials_.end() && m->second)
        tiling = std::max({std::abs(m->second->uv_scale.x), std::abs(m->second->uv_scale.y), 1.0f});
    for (const Uuid& t : refs->second) note_footprint(t, pixels * tiling);
}

Uuid GpuAssetCache::embedded_texture_key(const Uuid& model, std::uint32_t index) noexcept {
    return {model.hi ^ 0x6d6f64656c746578ull, model.lo ^ ((static_cast<std::uint64_t>(index) + 1) * 0x9e3779b97f4a7c15ull)};
}

std::optional<GpuAssetCache::EmbeddedRef> GpuAssetCache::EmbeddedRegistry::find(const Uuid& key) const {
    std::lock_guard lock(mutex);
    const auto it = refs.find(key);
    if (it == refs.end()) return std::nullopt;
    return it->second;
}

std::vector<std::uint32_t> GpuAssetCache::mesh_textures(const assets::CookedModel& model, std::uint32_t mesh) {
    std::vector<std::uint32_t> out;
    if (mesh >= model.meshes.size() || model.meshes[mesh].material >= model.materials.size()) return out;
    const assets::ModelMaterial& mat = model.materials[model.meshes[mesh].material];
    for (const std::int32_t t : {mat.base_color_texture, mat.metallic_roughness_texture, mat.normal_texture, mat.emissive_texture})
        if (t >= 0) out.push_back(static_cast<std::uint32_t>(t));
    return out;
}

void GpuAssetCache::note_model_footprint(const Uuid& model, std::uint32_t mesh, float pixels) {
    if (!residency_settings_.mip_streaming) return;
    const auto it = models_.find(model);
    if (it == models_.end()) return;
    for (const std::uint32_t t : mesh_textures(it->second->cpu, mesh)) note_footprint(embedded_texture_key(model, t), pixels);
}

void GpuAssetCache::note_reloading_model(const Uuid& model, std::uint32_t mesh, const math::Mat4& world, const render::Camera3D& camera) {
    if (!residency_settings_.mip_streaming) return;
    const auto it = model_hints_.find(model);
    if (it == model_hints_.end() || mesh >= it->second.bounds.size()) return;
    const float px = projected_pixels(camera, it->second.bounds[mesh].transformed(world), residency_settings_.screen_height);
    for (const std::uint32_t t : it->second.textures[mesh]) note_footprint(embedded_texture_key(model, t), px);
}

std::optional<std::uint32_t> GpuAssetCache::model_texture_level(const Uuid& model, std::uint32_t index) const {
    const auto m = models_.find(model);
    if (m == models_.end() || index >= m->second->textures.size()) return std::nullopt;
    const auto it = stream_.find(embedded_texture_key(model, index));
    return it == stream_.end() || it->second.levels == 0 ? 0u : it->second.level;
}

rhi::TextureHandle* GpuAssetCache::streamed_handle(const Uuid& key, Uuid* owner) {
    if (const auto it = textures_.find(key); it != textures_.end()) {
        if (owner) *owner = key;
        return &it->second;
    }
    const auto ref = embedded_->find(key);
    if (!ref) return nullptr;
    const auto m = models_.find(ref->model);
    if (m == models_.end() || ref->index >= m->second->textures.size()) return nullptr;
    if (owner) *owner = ref->model;
    return &m->second->textures[ref->index];
}

void GpuAssetCache::forget_model_streams(const GpuModel& model, const Uuid& uuid) {
    if (!model.textures.empty()) {
        ModelHint& hint = model_hints_[uuid];
        hint.bounds.clear();
        hint.textures.clear();
        for (std::uint32_t m = 0; m < model.meshes.size(); ++m) {
            hint.bounds.push_back(model.meshes[m].bounds);
            hint.textures.push_back(mesh_textures(model.cpu, m));
        }
    }
    for (std::uint32_t i = 0; i < model.textures.size(); ++i) {
        const Uuid key = embedded_texture_key(uuid, i);
        if (const auto it = stream_.find(key); it != stream_.end()) {
            it->second.levels = 0; // footprints stay, like texture assets
            it->second.level = 0;
            it->second.pending = -1;
            it->second.tail_bytes.clear();
        }
        if (loader_) loader_->forget(key);
    }
}

std::optional<std::uint32_t> GpuAssetCache::texture_level(const Uuid& uuid) const {
    if (!textures_.contains(uuid)) return std::nullopt;
    const auto it = stream_.find(uuid);
    return it == stream_.end() || it->second.levels == 0 ? 0u : it->second.level;
}

std::uint32_t GpuAssetCache::size_cap_level(std::uint32_t w, std::uint32_t h, std::size_t levels) const noexcept {
    if (max_texture_size_ == 0 || levels <= 1) return 0;
    std::uint32_t level = 0;
    while (level + 1 < levels && (std::max(w, h) >> level) > max_texture_size_) ++level;
    return level;
}

std::uint32_t GpuAssetCache::max_level(const Streamed& s) const noexcept {
    // The lowest detail allowed: the top level stays at least min_streamed_size on its longer edge.
    const std::uint32_t edge = std::max(s.width, s.height);
    const std::uint32_t floor_edge = std::max(residency_settings_.min_streamed_size, 1u);
    std::uint32_t level = 0;
    while (level + 1 < s.levels && (edge >> (level + 1)) >= floor_edge) ++level;
    return level;
}

std::uint32_t GpuAssetCache::wanted_level(const Streamed& s) const noexcept {
    // Level L has edge/2^L texels: keep the first level whose resolution still covers the footprint.
    const float edge = static_cast<float>(std::max(s.width, s.height));
    std::uint32_t level = 0;
    if (s.seen_pixels > 0.0f && edge > s.seen_pixels)
        level = static_cast<std::uint32_t>(std::floor(std::log2(edge / s.seen_pixels)));
    return std::min(level, max_level(s));
}

Result<rhi::TextureHandle> GpuAssetCache::upload_texture(const Uuid& uuid, const assets::CookedTexture& cooked) {
    // Mip streaming: a texture already seen on screen uploads only the levels it needs.
    std::uint32_t level = 0;
    Streamed* s = nullptr;
    if (residency_settings_.mip_streaming && !cooked.hdr && cooked.mips.size() > 1) {
        s = &stream_[uuid];
        s->width = cooked.mips[0].width;
        s->height = cooked.mips[0].height;
        s->levels = static_cast<std::uint32_t>(cooked.mips.size());
        s->tail_bytes = texture_tail_bytes(cooked);
        s->pending = -1;
        s->lower_since = 0;
        if (residency_stats_.frame - s->seen_frame <= 1) level = wanted_level(*s);
    }
    if (!cooked.mips.empty())
        level = std::max(level, size_cap_level(cooked.mips[0].width, cooked.mips[0].height, cooked.mips.size()));
    std::optional<assets::TextureCodec> codec;
    auto tex = upload_cooked_texture(*ctx_, cooked, allow_compressed_, &codec, level);
    if (!tex) {
        if (s) s->levels = 0;
        return tex;
    }
    if (codec) ++compressed_uploads_;
    textures_.emplace(uuid, *tex);
    std::size_t bytes = assets::upload_bytes(cooked);
    if (s) {
        s->level = level;
        bytes += s->tail_bytes[level] - s->tail_bytes[0]; // the levels above `level` were not uploaded
    } else if (level > 0) {
        const auto tail = texture_tail_bytes(cooked);
        bytes += tail[level] - tail[0];
    }
    make_resident(uuid, bytes);
    return tex;
}

void GpuAssetCache::replace_texture(const Uuid& uuid, const assets::CookedTexture& cooked, std::uint32_t level) {
    Uuid owner;
    rhi::TextureHandle* handle = streamed_handle(uuid, &owner);
    const auto st = stream_.find(uuid);
    if (!handle || st == stream_.end() || st->second.levels != cooked.mips.size()) return;
    Streamed& s = st->second;
    s.pending = -1;
    level = std::max(std::min(level, max_level(s)), size_cap_level(s.width, s.height, s.levels));
    if (level == s.level) return;
    std::optional<assets::TextureCodec> codec;
    auto tex = upload_cooked_texture(*ctx_, cooked, allow_compressed_, &codec, level);
    if (!tex) {
        GAMUT_LOG_WARN("assets", "mip streaming: re-upload of {} failed: {}", uuid.to_string(), tex.error().message);
        return; // the old levels stay
    }
    const rhi::TextureHandle old = *handle;
    // Safe while frames that sample the old texture are in flight: the device frees it once the GPU is done.
    ctx_->device().destroy(old);
    *handle = *tex;
    const Resident before = resident_[owner];
    if (owner == uuid) {
        make_resident(uuid, assets::upload_bytes(cooked) + s.tail_bytes[level] - s.tail_bytes[0]);
    } else {
        // An embedded model texture: the model's account changes by the levels added or dropped,
        // and its meshes' resolved materials point at the new handle.
        make_resident(owner, before.bytes + s.tail_bytes[level] - s.tail_bytes[s.level]);
        for (render::Material& m : models_[owner]->mesh_materials)
            for (rhi::TextureHandle* t : {&m.base_color_texture, &m.metallic_roughness_texture, &m.normal_texture, &m.emissive_texture})
                if (*t == old) *t = *tex;
    }
    resident_[owner].last_used = before.last_used;
    s.level = level;
    s.lower_since = 0;
    ++residency_stats_.restreams;
    materials_.clear(); // they hold the old handle
}

void GpuAssetCache::restream(const Uuid& uuid, std::uint32_t level) {
    Streamed& s = stream_[uuid];
    if (loader_) {
        s.pending = static_cast<std::int32_t>(level);
        loader_->forget(uuid); // the slot was taken: request a fresh decode
        (void)loader_->request(uuid, assets::LoadType::Texture, assets::LoadPriority::Normal);
        return;
    }
    if (!db_) return;
    const auto ref = embedded_->find(uuid);
    auto cooked = ref ? db_->load_model_texture(ref->model, ref->index, variant_filter()) : db_->load_texture(uuid);
    if (!cooked) {
        GAMUT_LOG_WARN("assets", "mip streaming: reload of {} failed: {}", uuid.to_string(), cooked.error().message);
        return;
    }
    replace_texture(uuid, *cooked, level);
}

void GpuAssetCache::stream_mips() {
    if (!residency_settings_.mip_streaming) return;
    const std::uint64_t now = residency_stats_.frame;
    const std::size_t budget = residency_settings_.budget_bytes;
    struct Change {
        Uuid id;
        std::uint32_t level;
        float priority;
    };
    std::vector<Change> drops, raises;
    std::vector<std::pair<Uuid, std::size_t>> in_use; // candidates for budget drops: (id, bytes)
    for (auto& [id, s] : stream_) {
        if (s.levels == 0 || s.pending >= 0 || !streamed_handle(id)) continue;
        if (now - s.seen_frame > 1) { // not on screen last frame: idle eviction handles it
            s.lower_since = 0;
            continue;
        }
        const std::uint32_t want = wanted_level(s);
        if (want < s.level) {
            raises.push_back({id, want, s.seen_pixels});
            in_use.emplace_back(id, s.tail_bytes[s.level]);
            s.lower_since = 0;
        } else if (want > s.level) {
            if (s.lower_since == 0) s.lower_since = now;
            if (now - s.lower_since >= residency_settings_.mip_drop_frames) drops.push_back({id, want, 0.0f});
            else in_use.emplace_back(id, s.tail_bytes[s.level]);
        } else {
            s.lower_since = 0;
            in_use.emplace_back(id, s.tail_bytes[s.level]);
        }
    }
    std::uint32_t left = residency_settings_.restreams_per_pump;
    std::size_t projected = residency_stats_.resident_bytes;
    for (const Change& c : drops) {
        if (left == 0) break;
        const Streamed& s = stream_[c.id];
        projected -= s.tail_bytes[s.level] - s.tail_bytes[c.level];
        restream(c.id, c.level);
        --left;
    }
    // Over the budget with nothing idle left: the largest textures in use give up their top level.
    if (budget > 0 && projected > budget) {
        std::sort(in_use.begin(), in_use.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        for (const auto& [id, bytes] : in_use) {
            if (left == 0 || projected <= budget) break;
            const Streamed& s = stream_[id];
            if (s.level >= max_level(s)) continue;
            projected -= s.tail_bytes[s.level] - s.tail_bytes[s.level + 1];
            restream(id, s.level + 1);
            ++residency_stats_.budget_drops;
            --left;
        }
        return; // no raises while over the budget
    }
    // Raises: the largest footprints first, and only while they fit the budget.
    std::sort(raises.begin(), raises.end(), [](const Change& a, const Change& b) { return a.priority > b.priority; });
    for (const Change& c : raises) {
        if (left == 0) break;
        const Streamed& s = stream_[c.id];
        std::uint32_t level = c.level; // the most detail that still fits the budget
        while (level < s.level && budget > 0 && projected + (s.tail_bytes[level] - s.tail_bytes[s.level]) > budget) ++level;
        if (level == s.level) continue;
        projected += s.tail_bytes[level] - s.tail_bytes[s.level];
        restream(c.id, level);
        --left;
    }
}

void GpuAssetCache::touch(const Uuid& uuid) noexcept {
    if (const auto it = resident_.find(uuid); it != resident_.end()) it->second.last_used = residency_stats_.frame;
}

std::vector<ResidentAsset> GpuAssetCache::resident_assets() const {
    std::vector<ResidentAsset> out;
    out.reserve(resident_.size());
    const std::uint64_t now = residency_stats_.frame;
    for (const auto& [uuid, r] : resident_)
        out.push_back({uuid, r.bytes, models_.contains(uuid), now > r.last_used ? now - r.last_used : 0});
    std::sort(out.begin(), out.end(), [](const ResidentAsset& a, const ResidentAsset& b) {
        if (a.bytes != b.bytes) return a.bytes > b.bytes;
        return a.uuid < b.uuid;
    });
    return out;
}

void GpuAssetCache::make_resident(const Uuid& uuid, std::size_t bytes) {
    Resident& r = resident_[uuid];
    residency_stats_.resident_bytes += bytes - r.bytes;
    r.bytes = bytes;
    r.last_used = residency_stats_.frame;
}

void GpuAssetCache::enforce_residency() {
    const std::size_t budget = residency_settings_.budget_bytes;
    residency_stats_.over_budget = false;
    if (budget == 0 || residency_stats_.resident_bytes <= budget) return;
    const std::uint64_t now = residency_stats_.frame;
    std::vector<std::pair<Uuid, Resident>> idle;
    for (const auto& [id, r] : resident_)
        if (now - r.last_used >= residency_settings_.min_idle_frames) idle.emplace_back(id, r);
    std::sort(idle.begin(), idle.end(), [](const auto& a, const auto& b) {
        if (a.second.last_used != b.second.last_used) return a.second.last_used < b.second.last_used;
        return a.second.bytes > b.second.bytes; // equally stale: free more per eviction
    });
    for (const auto& [id, r] : idle) {
        if (residency_stats_.resident_bytes <= budget) break;
        evict(id);
        ++residency_stats_.evicted;
        residency_stats_.evicted_bytes += r.bytes;
    }
    residency_stats_.over_budget = residency_stats_.resident_bytes > budget;
}

ResidencyStats GpuAssetCache::residency() const {
    ResidencyStats s = residency_stats_;
    s.resident_assets = static_cast<std::uint32_t>(resident_.size());
    for (const auto& [id, st] : stream_)
        if (st.levels > 0 && st.level > 0 && textures_.contains(id)) ++s.streamed_textures;
    return s;
}

namespace {
// The answer for an asset the loader knows about but the cache has not uploaded.
Error not_resident(const assets::AsyncLoader& loader, const Uuid& uuid, assets::LoadType type) {
    switch (loader.state(uuid, type)) {
    case assets::LoadState::Failed: return *loader.error(uuid, type);
    case assets::LoadState::Taken: // decoded and handed over, but the upload failed (logged)
        return make_error(ErrorCode::DeviceError, "upload of " + uuid.to_string() + " failed");
    default: return make_error(ErrorCode::Pending, uuid.to_string() + " is loading");
    }
}
} // namespace

Result<rhi::TextureHandle> GpuAssetCache::texture(const Uuid& uuid) {
    if (const auto it = textures_.find(uuid); it != textures_.end()) {
        touch(uuid);
        return it->second;
    }
    if (!db_) return make_error(ErrorCode::NotFound, "no asset database");
    if (loader_) {
        (void)loader_->request(uuid, assets::LoadType::Texture);
        if (const auto it = textures_.find(uuid); it != textures_.end()) return it->second; // never: uploads happen in pump()
        return not_resident(*loader_, uuid, assets::LoadType::Texture);
    }
    if (load_gate_ && load_gate_(uuid)) {
        ++gated_loads_;
        return make_error(ErrorCode::Pending, uuid.to_string() + " is importing");
    }
    auto cooked = db_->load_texture(uuid);
    if (!cooked) return std::move(cooked).error();
    return upload_texture(uuid, *cooked);
}

void GpuAssetCache::set_async_loading(jobs::JobSystem* jobs, const AsyncLoadingSettings& settings) {
    // Shader compiles in flight belong to the old job system: finish and install them.
    wait_shader_compiles();
    wait_impostor_bakes(); // ADR-0958; their uploads happen on the next impostor() call
    if (!pending_shaders_.empty() && install_compiled_shaders()) materials_.clear();
    if (loader_) {
        loader_->wait_idle();
        loader_.reset();
    }
    async_settings_ = settings;
    jobs_ = jobs;
    warm_builtin_shaders(); // ADR-1537: needs no database
    if (!jobs || !db_) return;
    assets::AssetDatabase* db = db_;
    loader_ = std::make_unique<assets::AsyncLoader>(
        jobs,
        [db, embedded = embedded_, keep = variant_filter()](const Uuid& uuid, assets::LoadType type) -> Result<assets::LoadPayload> {
            if (type == assets::LoadType::Texture) {
                const auto ref = embedded->find(uuid); // a model texture re-streaming its mips
                auto t = ref ? db->load_model_texture(ref->model, ref->index, keep) : db->load_texture(uuid);
                if (!t) return std::move(t).error();
                return assets::LoadPayload{std::move(t).value()};
            }
            auto m = db->load_model(uuid, keep);
            if (!m) return std::move(m).error();
            return assets::LoadPayload{std::move(m).value()};
        },
        assets::LoaderSettings{.max_in_flight = settings.max_in_flight});
}

bool GpuAssetCache::settled(const Uuid& uuid, assets::LoadType type) const {
    if (type == assets::LoadType::Texture ? textures_.contains(uuid) : models_.contains(uuid)) return true;
    if (!loader_) return true;
    const assets::LoadState s = loader_->state(uuid, type);
    return s == assets::LoadState::None || s == assets::LoadState::Failed || s == assets::LoadState::Taken;
}

void GpuAssetCache::prefetch(const Uuid& uuid, assets::LoadType type, assets::LoadPriority priority) {
    if (!loader_ || uuid.is_nil()) return;
    if (type == assets::LoadType::Texture ? textures_.contains(uuid) : models_.contains(uuid)) return;
    (void)loader_->request(uuid, type, priority);
}

std::uint32_t GpuAssetCache::pump() {
    GAMUT_PROFILE_SCOPE("GpuAssetCache::pump");
    ++residency_stats_.frame;
    // Eviction first: this frame's references have not touched anything yet, so "idle" means
    // unused during the last min_idle_frames frames, and new uploads below are never candidates.
    enforce_residency();
    stream_mips();
    if (!pending_shaders_.empty() && install_compiled_shaders()) materials_.clear();
    if (!loader_) return 0;
    async_stats_.uploaded_last_pump = 0;
    async_stats_.uploaded_bytes_last_pump = 0;
    auto ready = loader_->take(async_settings_.upload_budget_bytes);
    bool any_texture = false;
    for (auto& c : ready) {
        Status st;
        if (auto* tex = std::get_if<assets::CookedTexture>(&c.payload)) {
            if (embedded_->find(c.uuid)) { // model textures only ever re-stream (or arrive late)
                if (const auto s = stream_.find(c.uuid); s != stream_.end() && s->second.pending >= 0)
                    replace_texture(c.uuid, *tex, static_cast<std::uint32_t>(s->second.pending));
                continue;
            }
            if (textures_.contains(c.uuid)) {
                // A mip-streaming re-decode: swap in the requested levels.
                if (const auto s = stream_.find(c.uuid); s != stream_.end() && s->second.pending >= 0)
                    replace_texture(c.uuid, *tex, static_cast<std::uint32_t>(s->second.pending));
                continue;
            }
            auto r = upload_texture(c.uuid, *tex);
            if (!r) st = std::move(r).error();
            any_texture = true;
        } else {
            if (models_.contains(c.uuid)) continue;
            const Uuid id = c.uuid;
            auto r = add_model(id, std::move(std::get<assets::CookedModel>(c.payload)));
            if (!r) st = std::move(r).error();
            // add_model() evicted the id, which forgot the loader slot; the model is resident now.
        }
        if (!st.ok()) {
            ++async_stats_.failed;
            GAMUT_LOG_ERROR("assets", "upload of {} failed: {}", c.uuid.to_string(), st.error().message);
            continue;
        }
        ++async_stats_.uploaded;
        ++async_stats_.uploaded_last_pump;
        async_stats_.uploaded_bytes_last_pump += c.bytes;
    }
    // Materials resolved while a texture was loading hold an empty slot, and those resolved while
    // their shader compiled use built-in PBR: rebuild them.
    if (any_texture) materials_.clear();
    return async_stats_.uploaded_last_pump;
}

void GpuAssetCache::wait_impostor_bakes() {
    if (jobs::JobSystem* js = bake_jobs())
        for (auto& [key, imp] : impostors_)
            if (imp.pending) js->wait(imp.pending->counter);
}

void GpuAssetCache::set_background_bakes(jobs::JobSystem* jobs) {
    wait_impostor_bakes();
    bake_jobs_ = jobs;
}

void GpuAssetCache::finish_loads() {
    wait_shader_compiles();
    wait_impostor_bakes(); // uploaded on the next impostor() call (ADR-0958)
    if (!pending_shaders_.empty() && install_compiled_shaders()) materials_.clear();
    if (!loader_) return;
    for (;;) {
        loader_->wait_idle();
        (void)pump();
        const auto s = loader_->stats();
        if (s.queued == 0 && s.loading == 0 && s.decoded == 0) return;
    }
}

void GpuAssetCache::wait_loads() {
    wait_shader_compiles();
    if (loader_) loader_->wait_idle();
}

AsyncLoadingStats GpuAssetCache::async_stats() const {
    AsyncLoadingStats s = async_stats_;
    if (loader_) {
        const auto l = loader_->stats();
        s.pending = l.queued + l.loading + l.decoded;
        s.failed += l.failed;
    }
    s.shaders_compiling = static_cast<std::uint32_t>(pending_shaders_.size());
    return s;
}

Result<const render::EnvironmentMap*> GpuAssetCache::environment(const Uuid& uuid) {
    if (const auto it = environments_.find(uuid); it != environments_.end())
        return static_cast<const render::EnvironmentMap*>(it->second.get());
    if (const auto it = environment_errors_.find(uuid); it != environment_errors_.end()) return it->second;
    auto build = [&]() -> Result<std::unique_ptr<render::EnvironmentMap>> {
        if (!db_) return make_error(ErrorCode::NotFound, "no asset database");
        auto cooked = db_->load_texture(uuid);
        if (!cooked) return std::move(cooked).error();
        if (!cooked->hdr)
            return make_error(ErrorCode::InvalidArgument,
                              std::format("{}: environment maps need an HDR (.hdr) texture", cooked->name));
        // ADR-0236: the scene's DirectionalLight is the sun, so the photographed sun is clamped out
        // of the sky before it is projected into irradiance and prefiltered into reflections
        // (otherwise it lights every shadow a second time). The cooked SH holds the unclamped sky,
        // so it is re-projected from the clamped image (a 256x128 integral, well under a millisecond).
        render::ImageF hdr = cooked->hdr_image();
        const render::ExtractedSun sun = render::extract_sun(hdr);
        environment_suns_[uuid] = sun;
        if (sun.found) {
            GAMUT_LOG_INFO("runtime", "environment map {}: removed the sky's sun ({} texels, irradiance {:.2f} {:.2f} {:.2f}); the scene's directional light replaces it",
                            cooked->name, sun.texels, sun.irradiance.x, sun.irradiance.y, sun.irradiance.z);
            return render::EnvironmentMap::create(*ctx_, hdr, render::SphericalHarmonics9::project(hdr), env_bake_);
        }
        render::SphericalHarmonics9 sh;
        sh.coefficients = cooked->sh;
        return render::EnvironmentMap::create(*ctx_, hdr, sh, env_bake_);
    };
    auto env = build();
    if (!env) {
        GAMUT_LOG_ERROR("runtime", "environment map {}: {}", uuid.to_string(), env.error().message);
        environment_errors_.emplace(uuid, env.error());
        return std::move(env).error();
    }
    const render::EnvironmentMap* ptr = env->get();
    environments_.emplace(uuid, std::move(*env));
    return ptr;
}

render::ExtractedSun GpuAssetCache::environment_sun(const Uuid& uuid) const {
    const auto it = environment_suns_.find(uuid);
    return it != environment_suns_.end() ? it->second : render::ExtractedSun{};
}

Result<const render::EnvironmentMap*> GpuAssetCache::atmosphere(const render::AtmosphereSettings& s) {
    if (atmosphere_ && atmosphere_key_.same_as(s)) return static_cast<const render::EnvironmentMap*>(atmosphere_.get());
    GAMUT_PROFILE_SCOPE("GpuAssetCache::atmosphere");
    // Bake settings scale the cube; the sky itself is smooth, so a 64-128 px cube is plenty.
    render::EnvironmentBakeSettings bake = env_bake_;
    bake.cube_size = std::min(bake.cube_size, 128u);
    auto env = render::EnvironmentMap::create(*ctx_, render::render_atmosphere(s), bake);
    if (!env) return std::move(env).error();
    atmosphere_ = std::move(*env); // the previous cube is released once in-flight frames finish
    atmosphere_key_ = s;
    ++atmosphere_bakes_;
    return static_cast<const render::EnvironmentMap*>(atmosphere_.get());
}

Result<render::SceneRenderer*> GpuAssetCache::probe_renderer() {
    if (!probe_renderer_) {
        auto r = render::SceneRenderer::create(*ctx_);
        if (!r) return std::move(r).error();
        probe_renderer_ = std::move(*r);
        // Captures are small and viewed through rough reflections: skip SSAO, keep shadows.
        render::RenderSettings s = render::RenderSettings::preset(render::QualityTier::Medium);
        s.ssao = false;
        s.contact_shadows = false;
        s.shadow_cascades = 1;
        s.shadow_resolution = 1024;
        probe_renderer_->set_settings(s);
    }
    return probe_renderer_.get();
}

bool GpuAssetCache::texture_nearest(const Uuid& uuid) {
    if (uuid.is_nil() || !db_) return false;
    if (const auto it = nearest_.find(uuid); it != nearest_.end()) return it->second;
    const assets::AssetRecord* rec = db_->find(uuid);
    const bool nearest = rec && rec->kind == assets::AssetKind::Texture &&
                         assets::TextureImportSettings::from_json(rec->settings).nearest;
    nearest_.emplace(uuid, nearest);
    return nearest;
}

Result<render::Material> GpuAssetCache::material(const Uuid& uuid) {
    if (const auto it = materials_.find(uuid); it != materials_.end()) {
        // The material holds its textures' handles: keep them resident while it is in use.
        if (const auto refs = material_textures_.find(uuid); refs != material_textures_.end())
            for (const Uuid& t : refs->second) touch(t);
        return it->second;
    }
    auto build = [&]() -> Result<render::Material> {
        if (!db_) return make_error(ErrorCode::NotFound, "no asset database");
        auto src = db_->resolve_material(uuid); // instances inherit from their parents
        if (!src) return std::move(src).error();
        render::Material m;
        m.base_color = src->base_color;
        m.emissive = src->emissive;
        m.emissive_strength = src->emissive_strength;
        m.metallic = src->metallic;
        m.roughness = src->roughness;
        m.normal_scale = src->normal_scale;
        m.alpha_cutoff = src->alpha_cutoff;
        m.double_sided = src->double_sided;
        m.unlit = src->unlit;
        m.uv_scale = src->uv_scale;
        m.uv_offset = src->uv_offset;
        m.triplanar = src->triplanar;
        m.triplanar_object = src->triplanar_object;
        m.triplanar_sharpness = src->triplanar_sharpness;
        m.anti_tiling = src->anti_tiling;
        m.max_vertex_offset = src->max_vertex_offset;
        m.clearcoat = src->clearcoat;
        m.clearcoat_roughness = src->clearcoat_roughness;
        m.sheen_color = src->sheen_color;
        m.sheen_roughness = src->sheen_roughness;
        m.anisotropy = src->anisotropy;
        m.anisotropy_rotation = src->anisotropy_rotation;
        m.subsurface_color = src->subsurface_color;
        m.subsurface_thickness = src->subsurface_thickness;
        m.subsurface_skin = src->subsurface_skin;
        m.subsurface_radius = src->subsurface_radius;
        // Nearest when the material asks for it or its base colour texture is imported as pixel art.
        m.nearest_filter = src->filter == assets::TextureFilter::Nearest || texture_nearest(src->base_color_texture);
        m.shader_params = src->shader_params;
        std::vector<Uuid>& used = material_textures_[uuid];
        used.clear();
        if (!src->shader.is_nil()) {
            if (auto sh = surface_shader(src->shader); sh) {
                m.surface_shader = *sh;
                m.surface_never_discards = surface_shader_never_discards(src->shader);
                m.vertex_stage = surface_vertex_stage(src->shader);
                if (const render::SurfaceDeclarations* decl = surface_declarations(src->shader)) {
                    // Slots the material does not set take the shader's declared defaults.
                    for (const render::SurfaceParamDecl& p : decl->params)
                        if (!src->shader_param_set(p.slot)) m.shader_params[p.slot] = p.value;
                    m.shader_texture_count = static_cast<std::uint8_t>(decl->textures.size());
                    for (const render::SurfaceTextureDecl& t : decl->textures) {
                        rhi::TextureHandle& out = m.shader_textures[t.slot];
                        if (t.array) {
                            // Texture arrays come from engine systems (ADR-1282); assets show the default.
                            m.shader_texture_arrays |= static_cast<std::uint8_t>(1u << t.slot);
                            out = t.fallback == render::SurfaceTextureDefault::Black    ? ctx_->black_array()
                                  : t.fallback == render::SurfaceTextureDefault::Normal ? ctx_->flat_normal_array()
                                                                                        : ctx_->white_array();
                            continue;
                        }
                        out = t.fallback == render::SurfaceTextureDefault::Black    ? ctx_->black()
                              : t.fallback == render::SurfaceTextureDefault::Normal ? ctx_->flat_normal()
                                                                                    : ctx_->white();
                        const Uuid& ref = src->shader_textures[t.slot];
                        if (ref.is_nil()) continue;
                        const assets::AssetRecord* rec = db_->find(ref);
                        if (!rec || rec->kind != assets::AssetKind::Texture) {
                            GAMUT_LOG_WARN("assets", "material {}: shader texture '{}' {} is missing", uuid.to_string(), t.name,
                                            ref.to_string());
                            continue;
                        }
                        used.push_back(ref);
                        if (auto tex = texture(ref); tex) out = *tex;
                        else if (tex.error().code != ErrorCode::Pending)
                            GAMUT_LOG_WARN("assets", "material {}: {}", uuid.to_string(), tex.error().message);
                    }
                }
            }
            // else: already logged by surface_shader(); the material renders with built-in PBR
        }
        m.vertex_alpha_coverage_mask = src->vertex_alpha_coverage_mask;
        m.coverage_response = src->coverage_response;
        m.occlusion_strength = src->occlusion_strength;
        m.blend = static_cast<render::MaterialBlend>(src->blend);
        m.responsive = src->responsive;
        rhi::TextureHandle* slots[4] = {&m.base_color_texture, &m.metallic_roughness_texture, &m.normal_texture, &m.emissive_texture};
        const auto refs = src->textures();
        for (std::size_t i = 0; i < 4; ++i) {
            if (refs[i]->is_nil()) continue;
            used.push_back(*refs[i]);
            const assets::AssetRecord* rec = db_->find(*refs[i]);
            if (!rec || rec->kind != assets::AssetKind::Texture) {
                GAMUT_LOG_WARN("assets", "material {}: {} texture {} is missing", uuid.to_string(),
                                assets::kMaterialTextureSlotNames[i], refs[i]->to_string());
                continue;
            }
            if (auto t = texture(*refs[i]); t) *slots[i] = *t;
            else if (t.error().code != ErrorCode::Pending) // pump() rebuilds materials once it arrives
                GAMUT_LOG_WARN("assets", "material {}: {}", uuid.to_string(), t.error().message);
        }
        return m;
    };
    auto result = build();
    if (!result) GAMUT_LOG_WARN("assets", "{}", result.error().message);
    return materials_.emplace(uuid, std::move(result)).first->second;
}

namespace {
Result<rhi::ShaderHandle> create_surface_fragment(rhi::Device& device, std::string_view code, const std::string& name) {
    return create_surface_shader(device, code, name);
}
} // namespace

struct GpuAssetCache::PendingBuiltin {
    std::string code;
    Result<SurfaceShaderProgram> program{make_error(ErrorCode::Pending, "compiling")};
    std::atomic<bool> done{false};
};

void GpuAssetCache::warm_builtin_shaders() {
    if (!jobs_) return;
    const rhi::Backend backend = ctx_->device().capabilities().backend;
    const bool arrays = backend != rhi::Backend::GLES; // ADR-1286, as terrain_shader() and wrinkle_shader()
    const auto start = [&](BuiltinShader which, std::string code, const char* name) {
        if (builtin_compiles_[which]) return;
        auto p = std::make_shared<PendingBuiltin>();
        p->code = std::move(code);
        builtin_compiles_[which] = p;
        jobs_->submit(
            [p, backend, name] {
                GAMUT_PROFILE_SCOPE("compile built-in shader");
                p->program = compile_surface_program(p->code, name, backend);
                p->done.store(true, std::memory_order_release);
            },
            shader_jobs_.get(), jobs::Priority::Background);
    };
    if (!terrain_shader_) start(kBuiltinTerrain, std::string(terrain::terrain_surface_code(arrays)), "terrain");
    if (!eye_shader_) start(kBuiltinEye, std::string(eye_surface_code()), "eye");
    if (!wrinkle_shader_ && arrays) start(kBuiltinWrinkles, std::string(wrinkle_surface_code()), "wrinkles");
    if (!impostor_shader_) start(kBuiltinImpostor, std::string(render::impostor_surface_code()), "impostor"); // ADR-1541
}

Result<rhi::ShaderHandle> GpuAssetCache::builtin_fragment(BuiltinShader which, std::string_view code, const char* name) {
    std::shared_ptr<PendingBuiltin> p = std::move(builtin_compiles_[which]);
    builtin_compiles_[which].reset();
    if (p && !p->done.load(std::memory_order_acquire) && jobs_) jobs_->wait(*shader_jobs_); // already under way
    if (p && p->done.load(std::memory_order_acquire) && p->code == code) {
        ++builtin_prewarmed_;
        if (!p->program) return std::move(p->program).error();
        auto objects = create_surface_program(ctx_->device(), *p->program, name);
        if (!objects) return std::move(objects).error();
        return objects->fragment;
    }
    return create_surface_fragment(ctx_->device(), code, name);
}

Result<SurfaceShaderObjects> GpuAssetCache::builtin_program(BuiltinShader which, std::string_view code, const char* name) {
    std::shared_ptr<PendingBuiltin> p = std::move(builtin_compiles_[which]);
    builtin_compiles_[which].reset();
    if (p && !p->done.load(std::memory_order_acquire) && jobs_) jobs_->wait(*shader_jobs_);
    // Initialised once rather than default-then-assigned: GCC 15's -O2 inlining of the variant
    // move-assignment reports the replaced Pending error as maybe-uninitialized.
    const bool prewarmed = p && p->done.load(std::memory_order_acquire) && p->code == code;
    if (prewarmed) ++builtin_prewarmed_;
    Result<SurfaceShaderProgram> program =
        prewarmed ? std::move(p->program) : compile_surface_program(code, name, ctx_->device().capabilities().backend);
    if (!program) return std::move(program).error();
    return create_surface_program(ctx_->device(), *program, name);
}

struct GpuAssetCache::PendingShader {
    std::string path, code;
    Result<SurfaceShaderProgram> program{make_error(ErrorCode::Pending, "compiling")};
    std::atomic<bool> done{false};
};

void GpuAssetCache::install_shader(const Uuid& uuid, const std::string& path, const std::string& code, Result<SurfaceShaderProgram> program) {
    auto build = [&]() -> Result<rhi::ShaderHandle> {
        if (!program) return std::move(program).error();
        auto objects = create_surface_program(ctx_->device(), *program, path);
        if (!objects) return std::move(objects).error();
        shader_declarations_[uuid] = render::parse_surface_declarations(code);
        shader_never_discards_[uuid] = !render::surface_code_may_discard(code);
        if (objects->vertex) vertex_stages_[uuid] = std::make_unique<render::SurfaceVertexStage>(*objects->vertex);
        return objects->fragment;
    };
    auto result = build();
    if (!result) GAMUT_LOG_ERROR("assets", "{}", result.error().message);
    shaders_.insert_or_assign(uuid, std::move(result));
}

bool GpuAssetCache::install_compiled_shaders() {
    bool any = false;
    for (auto it = pending_shaders_.begin(); it != pending_shaders_.end();) {
        PendingShader& p = *it->second;
        if (!p.done.load(std::memory_order_acquire)) {
            ++it;
            continue;
        }
        install_shader(it->first, p.path, p.code, std::move(p.program));
        ++async_stats_.shaders_compiled;
        any = true;
        it = pending_shaders_.erase(it);
    }
    return any;
}

void GpuAssetCache::wait_shader_compiles() {
    if (jobs_ && !shader_jobs_->done()) jobs_->wait(*shader_jobs_);
}

Result<rhi::ShaderHandle> GpuAssetCache::surface_shader(const Uuid& uuid) {
    if (const auto it = shaders_.find(uuid); it != shaders_.end()) return it->second;
    if (pending_shaders_.contains(uuid)) return make_error(ErrorCode::Pending, "surface shader " + uuid.to_string() + " is compiling");
    if (loader_ && jobs_ && db_) {
        // ADR-0469: read the code here (the database is not thread-safe), compile on a worker.
        const assets::AssetRecord* rec = db_->find(uuid);
        if (!rec || rec->kind != assets::AssetKind::Shader) {
            auto e = make_error(ErrorCode::NotFound, "surface shader " + uuid.to_string() + " is missing");
            GAMUT_LOG_ERROR("assets", "{}", e.message);
            return shaders_.emplace(uuid, std::move(e)).first->second;
        }
        auto code = load_surface_shader_code(*db_, uuid);
        if (!code) {
            GAMUT_LOG_ERROR("assets", "{}", code.error().message);
            return shaders_.emplace(uuid, std::move(code).error()).first->second;
        }
        auto p = std::make_shared<PendingShader>();
        p->path = rec->path;
        p->code = std::move(code).value();
        const rhi::Backend backend = ctx_->device().capabilities().backend;
        pending_shaders_.emplace(uuid, p);
        jobs_->submit(
            [p, backend] {
                GAMUT_PROFILE_SCOPE("compile surface shader");
                p->program = compile_surface_program(p->code, p->path, backend);
                p->done.store(true, std::memory_order_release);
            },
            shader_jobs_.get(), jobs::Priority::Background);
        return make_error(ErrorCode::Pending, "surface shader " + uuid.to_string() + " is compiling");
    }
    // Synchronous: compile and create now.
    if (!db_) return shaders_.emplace(uuid, make_error(ErrorCode::NotFound, "no asset database")).first->second;
    const assets::AssetRecord* rec = db_->find(uuid);
    if (!rec || rec->kind != assets::AssetKind::Shader) {
        auto e = make_error(ErrorCode::NotFound, "surface shader " + uuid.to_string() + " is missing");
        GAMUT_LOG_ERROR("assets", "{}", e.message);
        return shaders_.emplace(uuid, std::move(e)).first->second;
    }
    const std::string path = rec->path; // records may move on refresh
    auto code = load_surface_shader_code(*db_, uuid);
    if (!code) {
        GAMUT_LOG_ERROR("assets", "{}", code.error().message);
        return shaders_.emplace(uuid, std::move(code).error()).first->second;
    }
    install_shader(uuid, path, *code, compile_surface_program(*code, path, ctx_->device().capabilities().backend));
    return shaders_.at(uuid);
}

Result<rhi::ShaderHandle> GpuAssetCache::terrain_shader() {
    if (!terrain_shader_) {
        // The 16-layer variant samples texture arrays, which OpenGL ES surface shaders lack (ADR-1286).
        const bool arrays = ctx_->device().capabilities().backend != rhi::Backend::GLES;
        terrain_shader_ = builtin_fragment(kBuiltinTerrain, terrain::terrain_surface_code(arrays), "terrain");
        terrain_arrays_ = arrays;
        if (!*terrain_shader_) GAMUT_LOG_ERROR("assets", "built-in terrain shader: {}", terrain_shader_->error().message);
    }
    return *terrain_shader_;
}

rhi::TextureHandle GpuAssetCache::flat_normal() const noexcept { return ctx_->flat_normal(); }

void GpuAssetCache::destroy_terrain_gpu(TerrainGpu& g) {
    auto& dev = ctx_->device();
    for (rhi::TextureHandle* t : {&g.weights, &g.albedo, &g.normals, &g.table}) {
        if (*t) dev.destroy(*t);
        *t = {};
    }
}

void GpuAssetCache::retire_terrain_textures() {
    ++terrain_epoch_;
    // A few hundred extracts (several seconds) of grace so views that skip a terrain for a
    // while, or alternate between scenes, do not rebuild its arrays.
    constexpr std::uint64_t kGrace = 600;
    for (auto it = terrain_gpu_.begin(); it != terrain_gpu_.end();) {
        if (terrain_epoch_ - it->second.used > kGrace || it->second.data.expired()) {
            destroy_terrain_gpu(it->second);
            it = terrain_gpu_.erase(it);
        } else {
            ++it;
        }
    }
}

namespace {
// Group `g` of the splat weights over samples [x0, x0 + w) x [z0, z0 + h) as RGBA8 bytes.
std::vector<std::uint8_t> splat_rect(const terrain::Heightfield& hf, std::uint32_t g, std::uint32_t x0, std::uint32_t z0,
                                     std::uint32_t w, std::uint32_t h) {
    std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4);
    std::size_t k = 0;
    for (std::uint32_t z = z0; z < z0 + h; ++z)
        for (std::uint32_t x = x0; x < x0 + w; ++x) {
            const std::uint32_t word = hf.splat_word(g, hf.splat_index(x, z));
            for (std::uint32_t c = 0; c < 4; ++c) out[k++] = static_cast<std::uint8_t>((word >> (8 * c)) & 0xFFu);
        }
    return out;
}
} // namespace

GpuAssetCache::TerrainTextures GpuAssetCache::terrain_textures(std::uint64_t key, const std::shared_ptr<terrain::Heightfield>& data,
                                                               const std::array<rhi::TextureHandle, 16>& albedo,
                                                               const std::array<rhi::TextureHandle, 16>& normals,
                                                               std::uint32_t layer_size, const std::array<math::Vec4, 32>& table) {
    auto& dev = ctx_->device();
    TerrainGpu& g = terrain_gpu_[key];
    g.used = terrain_epoch_;
    TerrainTextures out{ctx_->black_array(), ctx_->white_array(), ctx_->flat_normal_array(), ctx_->white()};

    // Splat weights: one RGBA8 layer per group of four paint layers, a texel per splat sample
    // (which may be finer than the heights, ADR-1289).
    if (data && !data->empty()) {
        const terrain::Heightfield& hf = *data;
        const std::uint32_t n = hf.splat_resolution(), groups = hf.splat_groups(), k = hf.splat_scale;
        const bool remake = !g.weights || g.data_ptr != &hf || g.data.expired() || g.resolution != n || g.groups != groups ||
                            g.revisions.size() != hf.chunk_revisions.size();
        if (remake) {
            if (g.weights) dev.destroy(g.weights);
            rhi::TextureDesc d;
            d.name = "terrain weights";
            d.type = rhi::TextureType::Tex2DArray;
            d.format = rhi::Format::RGBA8_UNORM;
            d.width = d.height = n;
            d.depth_or_layers = groups;
            auto made = dev.create_texture(d);
            g.weights = made ? *made : rhi::TextureHandle{};
            g.data = data;
            g.data_ptr = &hf;
            g.resolution = n;
            g.groups = groups;
            g.revisions.assign(hf.chunk_revisions.size(), ~0ull);
            if (!made) GAMUT_LOG_ERROR("assets", "terrain weights ({}x{}x{}): {}", n, n, groups, made.error().message);
        }
        if (g.weights) {
            // The bounding box of the chunks whose revision moved, uploaded once per group.
            const std::uint32_t cps = hf.chunks_per_side();
            std::uint32_t x0 = n, z0 = n, x1 = 0, z1 = 0;
            // A heightfield smaller than one chunk has no chunk grid (cps == 0) even if
            // chunk_revisions was filled in by hand: nothing to divide by, so nothing to scan.
            for (std::size_t c = 0; cps != 0 && c < g.revisions.size(); ++c) {
                if (g.revisions[c] == hf.chunk_revisions[c]) continue;
                const auto cx = static_cast<std::uint32_t>(c % cps), cz = static_cast<std::uint32_t>(c / cps);
                x0 = std::min(x0, cx * terrain::kChunkQuads * k);
                z0 = std::min(z0, cz * terrain::kChunkQuads * k);
                x1 = std::max(x1, std::min(n - 1, (cx + 1) * terrain::kChunkQuads * k));
                z1 = std::max(z1, std::min(n - 1, (cz + 1) * terrain::kChunkQuads * k));
                g.revisions[c] = hf.chunk_revisions[c];
            }
            if (cps == 0 && remake) x0 = z0 = 0, x1 = z1 = n - 1;
            if (x0 <= x1 && z0 <= z1) {
                auto cmd = dev.begin_commands();
                for (std::uint32_t grp = 0; grp < groups; ++grp)
                    cmd.upload_texture_region(g.weights, splat_rect(hf, grp, x0, z0, x1 - x0 + 1, z1 - z0 + 1), x0, z0, x1 - x0 + 1,
                                              z1 - z0 + 1, 0, grp);
                cmd.submit();
            }
            out.weights = g.weights;
        }
    }

    // Layer arrays: as many layers as the last valid source needs; redrawn per changed layer.
    const auto update_array = [&](rhi::TextureHandle& arr, std::array<rhi::TextureHandle, 16>& have, std::uint32_t& have_layers,
                                  const std::array<rhi::TextureHandle, 16>& want, bool srgb, math::Color fill, const char* name) {
        std::uint32_t layers = 0;
        for (std::uint32_t i = 0; i < 16; ++i)
            if (want[i]) layers = i + 1;
        if (layers == 0) {
            if (arr) dev.destroy(arr);
            arr = {};
            have = {};
            have_layers = 0;
            return;
        }
        if (!arr || have_layers != layers || g.layer_size != layer_size) {
            if (arr) dev.destroy(arr);
            std::array<render::TextureArrayLayer, 16> src{};
            for (std::uint32_t i = 0; i < layers; ++i) src[i] = {want[i], fill};
            auto made = render::build_texture_array(*ctx_, std::span(src.data(), layers), layer_size, srgb, name);
            arr = made ? *made : rhi::TextureHandle{};
            if (!made) GAMUT_LOG_ERROR("assets", "{}: {}", name, made.error().message);
            have = want;
            have_layers = layers;
            return;
        }
        for (std::uint32_t i = 0; i < layers; ++i)
            if (have[i] != want[i]) {
                if (auto st = render::update_texture_array_layer(*ctx_, arr, i, {want[i], fill}); !st)
                    GAMUT_LOG_ERROR("assets", "{} layer {}: {}", name, i, st.error().message);
                have[i] = want[i];
            }
    };
    update_array(g.albedo, g.albedo_src, g.albedo_layers, albedo, true, {1, 1, 1, 1}, "terrain layers");
    update_array(g.normals, g.normal_src, g.normal_layers, normals, false, {0.5f, 0.5f, 1.0f, 1.0f}, "terrain normals");
    g.layer_size = layer_size;
    if (g.albedo) out.albedo = g.albedo;
    if (g.normals) out.normals = g.normals;

    // Layer table: 16 x 2 RGBA16F, re-uploaded when it changes.
    if (!g.table || g.table_data != table) {
        if (!g.table) {
            rhi::TextureDesc d;
            d.name = "terrain layer table";
            d.format = rhi::Format::RGBA16_FLOAT;
            d.width = 16;
            d.height = 2;
            if (auto made = dev.create_texture(d)) g.table = *made;
        }
        if (g.table) {
            std::vector<std::uint8_t> px(16 * 2 * 8);
            for (std::size_t i = 0; i < table.size(); ++i)
                for (int c = 0; c < 4; ++c) {
                    const std::uint16_t h = render::float_to_half(table[i][c]);
                    std::memcpy(px.data() + i * 8 + static_cast<std::size_t>(c) * 2, &h, 2);
                }
            auto cmd = dev.begin_commands();
            cmd.upload_texture(g.table, px);
            cmd.submit();
            g.table_data = table;
        }
    }
    if (g.table) out.table = g.table;
    return out;
}

Result<rhi::ShaderHandle> GpuAssetCache::wrinkle_shader() {
    if (!wrinkle_shader_) {
        // Texture arrays, which OpenGL ES surface shaders lack (ADR-1286).
        if (ctx_->device().capabilities().backend == rhi::Backend::GLES)
            wrinkle_shader_ = Result<rhi::ShaderHandle>(make_error(ErrorCode::Unsupported, "wrinkle maps need texture arrays"));
        else
            wrinkle_shader_ = builtin_fragment(kBuiltinWrinkles, wrinkle_surface_code(), "wrinkles");
        if (!*wrinkle_shader_ && wrinkle_shader_->error().code != ErrorCode::Unsupported)
            GAMUT_LOG_ERROR("assets", "built-in wrinkle shader: {}", wrinkle_shader_->error().message);
    }
    return *wrinkle_shader_;
}

Result<rhi::ShaderHandle> GpuAssetCache::eye_shader() {
    if (!eye_shader_) {
        eye_shader_ = builtin_fragment(kBuiltinEye, eye_surface_code(), "eye");
        if (!*eye_shader_) GAMUT_LOG_ERROR("assets", "built-in eye shader: {}", eye_shader_->error().message);
    }
    return *eye_shader_;
}


const GpuAssetCache::Impostor* GpuAssetCache::impostor(const scene::MeshRendererComponent& mr, const scene::ProceduralMesh* pm,
                                                       const render::ImpostorBakeSettings& bake) {
    std::uint64_t key = 1469598103934665603ull;
    const auto mix_in = [&key](const void* data, std::size_t n) {
        const auto* b = static_cast<const std::uint8_t*>(data);
        for (std::size_t i = 0; i < n; ++i) key = (key ^ b[i]) * 1099511628211ull;
    };
    const bool procedural = pm && !pm->indices.empty();
    if (procedural) mix_in(&pm->id, sizeof(pm->id));
    else {
        mix_in(&mr.mesh_asset, sizeof(mr.mesh_asset));
        mix_in(&mr.mesh_index, sizeof(mr.mesh_index));
        if (mr.mesh_asset.is_nil()) mix_in(mr.primitive.data(), mr.primitive.size());
    }
    mix_in(&mr.material_asset, sizeof(mr.material_asset));
    mix_in(&mr.base_color, sizeof(mr.base_color));
    mix_in(&bake, sizeof(bake));
    if (const auto it = impostors_.find(key); it != impostors_.end()) {
        Impostor& found = it->second;
        if (found.pending) {
            if (!found.pending->counter.done()) return nullptr;
            auto job = std::move(found.pending);
            found.pending.reset();
            return finish_impostor(found, std::move(job->result));
        }
        return found.failed ? nullptr : &found;
    }
    Impostor& out = impostors_[key];
    out.failed = true;
    const auto fail = [&](std::string_view why) -> const Impostor* {
        GAMUT_LOG_WARN("render", "foliage impostor not baked: {}", why);
        return nullptr;
    };
    if (!impostor_shader_) {
        impostor_shader_ = builtin_program(kBuiltinImpostor, render::impostor_surface_code(), "impostor"); // ADR-1541
        if (!*impostor_shader_) GAMUT_LOG_ERROR("render", "built-in impostor shader: {}", impostor_shader_->error().message);
    }
    if (!*impostor_shader_ || !(*impostor_shader_)->vertex) return fail("the impostor shader is unavailable");

    // CPU geometry and the look the bake shades it with.
    render::MeshData mesh;
    render::ImpostorLook look;
    render::Image texture;
    if (procedural) {
        mesh.vertices.resize(pm->positions.size());
        for (std::size_t i = 0; i < pm->positions.size(); ++i) {
            mesh.vertices[i].position = pm->positions[i];
            if (i < pm->normals.size()) mesh.vertices[i].normal = pm->normals[i];
            if (i < pm->uvs.size()) mesh.vertices[i].uv = pm->uvs[i];
            if (i < pm->colors.size()) mesh.vertices[i].color = pm->colors[i];
        }
        mesh.indices = pm->indices;
    } else if (!mr.mesh_asset.is_nil() && db_) {
        auto model = db_->load_model_geometry(mr.mesh_asset);
        if (!model) return fail(model.error().message);
        if (mr.mesh_index >= model->meshes.size()) return fail("mesh index out of range");
        mesh = std::move(model->meshes[mr.mesh_index].data);
        if (model->meshes[mr.mesh_index].material < model->materials.size()) {
            const assets::ModelMaterial& mm = model->materials[model->meshes[mr.mesh_index].material];
            look.base_color = mm.base_color;
            look.alpha_cutoff = mm.alpha_cutoff;
            if (mm.base_color_texture >= 0 && mr.material_asset.is_nil())
                if (auto t = db_->load_model_texture(mr.mesh_asset, static_cast<std::uint32_t>(mm.base_color_texture)); t && !t->mips.empty()) {
                    std::size_t level = 0;
                    while (level + 1 < t->mips.size() && t->mips[level].width > 512) ++level;
                    if (auto img = assets::rgba8_level(*t, level)) texture = std::move(*img);
                }
        }
    } else if (!mr.primitive.empty()) {
        mesh = primitive_mesh_data(mr.primitive);
        if (mesh.indices.empty()) return fail("unknown primitive");
    } else {
        return fail("the renderer has no mesh");
    }
    if (!mr.material_asset.is_nil() && db_) {
        if (auto mat = db_->load_material(mr.material_asset)) {
            look.base_color = mat->base_color;
            look.alpha_cutoff = mat->alpha_cutoff;
            look.uv_scale = mat->uv_scale;
            look.uv_offset = mat->uv_offset;
            if (!mat->base_color_texture.is_nil())
                if (auto t = db_->load_texture(mat->base_color_texture); t && !t->mips.empty()) {
                    std::size_t level = 0;
                    while (level + 1 < t->mips.size() && t->mips[level].width > 512) ++level;
                    if (auto img = assets::rgba8_level(*t, level)) texture = std::move(*img);
                }
        }
    }
    look.base_color = {look.base_color.r * mr.base_color.r, look.base_color.g * mr.base_color.g, look.base_color.b * mr.base_color.b,
                       look.base_color.a * mr.base_color.a};
    out.cast_shadows = mr.cast_shadows;
    out.roughness = mr.roughness;
    if (jobs::JobSystem* js = bake_jobs()) {
        auto job = std::make_shared<ImpostorBakeJob>();
        job->mesh = std::move(mesh);
        job->texture = std::move(texture);
        job->look = look;
        job->settings = bake;
        out.pending = job;
        js->submit(
            [job] {
                if (!job->texture.empty()) job->look.base_color_texture = &job->texture;
                job->result = render::bake_impostor(job->mesh, job->look, job->settings);
                job->mesh = {};
                job->texture = {};
            },
            &job->counter, jobs::Priority::Background);
        out.failed = false;
        return nullptr;
    }
    if (!texture.empty()) look.base_color_texture = &texture;
    auto atlas = render::bake_impostor(mesh, look, bake);
    return finish_impostor(out, std::move(atlas));
}

std::uint32_t GpuAssetCache::impostor_bakes_pending() const noexcept {
    std::uint32_t n = 0;
    for (const auto& [key, imp] : impostors_) n += imp.pending ? 1u : 0u;
    return n;
}

const GpuAssetCache::Impostor* GpuAssetCache::finish_impostor(Impostor& out, Result<render::ImpostorAtlas> atlas) {
    out.failed = true;
    const auto fail = [&](std::string_view why) -> const Impostor* {
        GAMUT_LOG_WARN("render", "foliage impostor not baked: {}", why);
        return nullptr;
    };
    if (!atlas) return fail(atlas.error().message);
    ++impostor_bakes_;
    auto albedo = ctx_->create_texture(atlas->albedo, {.srgb = true, .mipmaps = true, .name = "impostor albedo"});
    auto normal = ctx_->create_texture(atlas->normal, {.srgb = false, .mipmaps = true, .name = "impostor normal"});
    auto quad = ctx_->create_mesh(render::impostor_quad(atlas->center, atlas->radius), "impostor quad");
    if (!albedo || !normal || !quad) {
        if (albedo) ctx_->device().destroy(*albedo);
        if (normal) ctx_->device().destroy(*normal);
        if (quad) ctx_->destroy(*quad);
        return fail("GPU upload failed");
    }
    out.albedo = *albedo;
    out.normal = *normal;
    out.quad = *quad;
    render::Material& m = out.material;
    m.surface_shader = (*impostor_shader_)->fragment;
    m.vertex_stage = &*(*impostor_shader_)->vertex;
    m.shader_params[0] = {atlas->center.x, atlas->center.y, atlas->center.z, atlas->radius};
    m.shader_params[1] = {static_cast<float>(atlas->frames), 0, 0, 0};
    m.shader_textures[0] = out.albedo;
    m.shader_textures[1] = out.normal;
    m.shader_texture_count = 2;
    m.base_color_texture = out.albedo; // shadow casters alpha-test the nearest frame through it
    m.alpha_cutoff = 0.5f;
    m.double_sided = true;
    m.cast_shadows = out.cast_shadows;
    m.roughness = std::clamp(out.roughness, 0.6f, 1.0f);
    m.metallic = 0.0f;
    // The quad turns to face the viewer: bounds grow by the sphere radius (instances may scale it).
    m.max_vertex_offset = std::min(atlas->radius * 2.0f, 100.0f);
    atlas->albedo = {};
    atlas->normal = {};
    out.atlas_info = std::move(*atlas);
    out.failed = false;
    return &out;
}

const render::SurfaceVertexStage* GpuAssetCache::surface_vertex_stage(const Uuid& uuid) {
    if (!shaders_.contains(uuid)) (void)surface_shader(uuid);
    const auto it = vertex_stages_.find(uuid);
    return it == vertex_stages_.end() ? nullptr : it->second.get();
}

bool GpuAssetCache::surface_shader_never_discards(const Uuid& uuid) {
    if (!shaders_.contains(uuid)) (void)surface_shader(uuid);
    const auto it = shader_never_discards_.find(uuid);
    return it != shader_never_discards_.end() && it->second;
}

const render::SurfaceDeclarations* GpuAssetCache::surface_declarations(const Uuid& uuid) {
    if (!shaders_.contains(uuid)) (void)surface_shader(uuid);
    const auto it = shader_declarations_.find(uuid);
    return it == shader_declarations_.end() ? nullptr : &it->second;
}

void GpuAssetCache::evict_shaders() {
    // Compiles in flight may have read the old code: let them finish and drop their results.
    wait_shader_compiles();
    pending_shaders_.clear();
    materials_.clear(); // they hold the shader handles
    for (auto& [id, sh] : shaders_)
        if (sh) ctx_->device().destroy(*sh);
    shaders_.clear();
    for (auto& [id, stage] : vertex_stages_)
        for (auto sh : stage->shaders)
            if (sh) ctx_->device().destroy(sh);
    vertex_stages_.clear();
    shader_declarations_.clear();
    shader_never_discards_.clear();
}

Result<const GpuModel*> GpuAssetCache::model(const Uuid& uuid) {
    if (const auto it = models_.find(uuid); it != models_.end()) {
        touch(uuid);
        return static_cast<const GpuModel*>(it->second.get());
    }
    if (!db_) return make_error(ErrorCode::NotFound, "no asset database");
    if (loader_) {
        (void)loader_->request(uuid, assets::LoadType::Model);
        return not_resident(*loader_, uuid, assets::LoadType::Model);
    }
    if (load_gate_ && load_gate_(uuid)) {
        ++gated_loads_;
        return make_error(ErrorCode::Pending, uuid.to_string() + " is importing");
    }
    auto cooked = db_->load_model(uuid, variant_filter());
    if (!cooked) return std::move(cooked).error();
    return add_model(uuid, std::move(cooked).value());
}

Result<const GpuModel*> GpuAssetCache::model_now(const Uuid& uuid) {
    LoadGate gate = std::exchange(load_gate_, nullptr);
    auto r = model(uuid);
    load_gate_ = std::move(gate);
    return r;
}

Result<const GpuModel*> GpuAssetCache::add_model(const Uuid& uuid, assets::CookedModel model) {
    GAMUT_PROFILE_SCOPE("GpuAssetCache::add_model");
    evict(uuid);
    const std::size_t bytes = assets::upload_bytes(model);
    auto gpu = std::make_unique<GpuModel>();
    auto fail = [&](Error e) -> Result<const GpuModel*> {
        for (auto& m : gpu->meshes) ctx_->destroy(m);
        for (auto& t : gpu->textures) ctx_->device().destroy(t);
        return e;
    };
    std::size_t skipped_bytes = 0; // top levels of streamed textures that were not uploaded
    for (std::uint32_t i = 0; i < model.textures.size(); ++i) {
        const assets::CookedTexture& t = model.textures[i];
        std::uint32_t level = 0;
        Streamed* s = nullptr;
        if (residency_settings_.mip_streaming && !t.hdr && t.mips.size() > 1) {
            const Uuid key = embedded_texture_key(uuid, i);
            {
                std::lock_guard lock(embedded_->mutex);
                embedded_->refs[key] = {uuid, i};
            }
            s = &stream_[key];
            s->width = t.mips[0].width;
            s->height = t.mips[0].height;
            s->levels = static_cast<std::uint32_t>(t.mips.size());
            s->tail_bytes = texture_tail_bytes(t);
            s->pending = -1;
            s->lower_since = 0;
            // Re-uploads after an eviction start at the level the last footprint needed.
            if (residency_stats_.frame - s->seen_frame <= 1) level = wanted_level(*s);
        }
        if (!t.mips.empty()) level = std::max(level, size_cap_level(t.mips[0].width, t.mips[0].height, t.mips.size()));
        std::optional<assets::TextureCodec> codec;
        auto tex = upload_cooked_texture(*ctx_, t, allow_compressed_, &codec, level);
        if (!tex) {
            if (s) s->levels = 0;
            return fail(std::move(tex).error());
        }
        if (codec) ++compressed_uploads_;
        if (s) {
            s->level = level;
            skipped_bytes += s->tail_bytes[0] - s->tail_bytes[level];
        } else if (level > 0) {
            const auto tail = texture_tail_bytes(t);
            skipped_bytes += tail[0] - tail[level];
        }
        gpu->textures.push_back(*tex);
    }
    auto tex_or = [&](std::int32_t i) { return i >= 0 ? gpu->textures[static_cast<std::size_t>(i)] : rhi::TextureHandle{}; };
    std::unordered_map<std::uint32_t, std::array<rhi::TextureHandle, 3>> wrinkle_arrays; // per material
    for (auto& mesh : model.meshes) {
        std::vector<math::Aabb> bounds;
        std::int32_t max_joint = -1;
        if (mesh.data.skinned()) {
            for (std::size_t v = 0; v < mesh.data.skin.size(); ++v) {
                const render::SkinVertex& sv = mesh.data.skin[v];
                for (int k = 0; k < 4; ++k) {
                    if (sv.weights[k] <= 0.0f) continue;
                    const std::uint16_t j = sv.joints[k];
                    if (j >= bounds.size()) bounds.resize(j + 1u);
                    bounds[j].expand(mesh.data.vertices[v].position);
                    max_joint = std::max<std::int32_t>(max_joint, j);
                }
            }
        }
        gpu->joint_bounds.push_back(std::move(bounds));
        gpu->max_joint.push_back(max_joint);
        auto g = ctx_->create_mesh(mesh.data, mesh.name);
        if (!g) return fail(std::move(g).error());
        gpu->meshes.push_back(*g);
        const assets::ModelMaterial& src = model.materials[mesh.material];
        render::Material m;
        m.base_color = src.base_color;
        m.emissive = src.emissive;
        m.emissive_strength = src.emissive_strength;
        m.metallic = src.metallic;
        m.roughness = src.roughness;
        m.normal_scale = src.normal_scale;
        m.alpha_cutoff = src.alpha_cutoff;
        m.blend = static_cast<render::MaterialBlend>(src.blend); // ADR-2413
        m.clearcoat = src.clearcoat;
        m.clearcoat_roughness = src.clearcoat_roughness;
        m.sheen_color = {src.sheen_color[0], src.sheen_color[1], src.sheen_color[2]};
        m.sheen_roughness = src.sheen_roughness;
        m.anisotropy = src.anisotropy;
        m.anisotropy_rotation = src.anisotropy_rotation;
        m.subsurface_color = {src.subsurface_color[0], src.subsurface_color[1], src.subsurface_color[2]};
        m.subsurface_thickness = src.subsurface_thickness;
        m.subsurface_skin = src.subsurface_skin;
        m.subsurface_radius = src.subsurface_radius;
        m.double_sided = src.double_sided;
        m.unlit = src.unlit;
        m.base_color_texture = tex_or(src.base_color_texture);
        m.metallic_roughness_texture = tex_or(src.metallic_roughness_texture);
        m.occlusion_strength = m.metallic_roughness_texture ? src.occlusion_strength : 0.0f;
        m.normal_texture = tex_or(src.normal_texture);
        m.emissive_texture = tex_or(src.emissive_texture);
        // Eyeballs get the built-in eye shader (ADR-0412); the draw scales its parameters.
        std::optional<EyeSetup> eyes = find_eyes(model, static_cast<std::size_t>(&mesh - model.meshes.data()));
        if (eyes) {
            if (auto sh = eye_shader(); sh) {
                m.surface_shader = *sh;
                m.shader_params = eye_shader_params(*eyes, {1, 1, 1});
            } else {
                eyes.reset();
            }
        }
        gpu->eyes.push_back(eyes);
        // Expression wrinkle maps (ADR-1381): three texture arrays per material, shared by its meshes.
        std::optional<WrinkleSetup> wrinkles;
        if (!eyes && src.wrinkles.present()) wrinkles = wrinkle_setup(src.wrinkles, mesh.data.morphs);
        if (wrinkles) {
            auto sh = wrinkle_shader();
            auto& arrays = wrinkle_arrays[mesh.material];
            if (sh && !arrays[0]) {
                const assets::CookedTexture& wm = model.textures[static_cast<std::size_t>(src.wrinkles.normal[0])];
                const std::uint32_t size = std::clamp<std::uint32_t>(wm.mips.empty() ? 1024u : std::bit_ceil(wm.mips[0].width), 64u, 1024u);
                const auto layers = [&](const std::int32_t* idx, std::size_t n) {
                    std::vector<render::TextureArrayLayer> l(n);
                    for (std::size_t k = 0; k < n; ++k) l[k].texture = tex_or(idx[k]);
                    return l;
                };
                auto wn = render::build_texture_array(*ctx_, layers(src.wrinkles.normal, 3), size, false, src.name + " wrinkle normals");
                auto wc = render::build_texture_array(*ctx_, layers(src.wrinkles.color, 3), size, true, src.name + " wrinkle colours");
                auto wk = render::build_texture_array(*ctx_, layers(src.wrinkles.mask, 4), size, false, src.name + " wrinkle masks");
                if (wn && wc && wk) {
                    arrays = {*wn, *wc, *wk};
                    for (const rhi::TextureHandle t : arrays) gpu->textures.push_back(t); // destroyed with the model
                } else {
                    for (auto* r : {&wn, &wc, &wk})
                        if (*r) ctx_->device().destroy(**r);
                    GAMUT_LOG_WARN("assets", "{}: wrinkle texture arrays failed; expression wrinkles off", src.name);
                    arrays = {};
                }
            }
            if (sh && arrays[0]) {
                m.surface_shader = *sh;
                m.shader_params = {};
                m.shader_textures = {arrays[0], arrays[1], arrays[2], {}};
                m.shader_texture_count = 3;
                m.shader_texture_arrays = 0b111;
            } else {
                wrinkles.reset();
            }
        }
        gpu->wrinkles.push_back(std::move(wrinkles));
        gpu->mesh_materials.push_back(m);
        // GPU owns the geometry now; keep only counts/bounds-relevant metadata on the CPU side
        // (and base vertices of meshes with morph targets or a pose network, which are morphed on
        // the CPU; ADR-1378).
        if (mesh.data.morphs.empty() && mesh.pose_network < 0) {
            mesh.data.vertices.clear();
            mesh.data.vertices.shrink_to_fit();
        }
        mesh.data.indices.clear();
        mesh.data.indices.shrink_to_fit();
    }
    model.textures.clear();
    for (const auto& n : model.nodes)
        if (!n.morph_weights.empty()) gpu->node_morph_weights.emplace_back(n.name, n.morph_weights);
    for (const auto& n : model.nodes) gpu->skeleton.push_back({.name = n.name, .parent = n.parent, .rest = {n.translation, n.rotation, n.scale}});
    gpu->cpu = std::move(model);
    const GpuModel* raw = gpu.get();
    models_[uuid] = std::move(gpu);
    make_resident(uuid, bytes - std::min(bytes, skipped_bytes));
    return raw;
}

const render::GpuMesh* GpuAssetCache::procedural(const scene::ProceduralMesh& mesh) {
    auto [it, inserted] = procedural_.try_emplace(mesh.id);
    ProceduralEntry& entry = it->second;
    entry.last_used = procedural_clock_;
    if (!inserted) return entry.failed ? nullptr : &entry.mesh;
    if (mesh.positions.empty() || mesh.indices.empty()) {
        entry.failed = true;
        return nullptr;
    }
    const render::MeshData data = procedural_mesh_data(mesh); // shared with lightmap baking
    auto g = ctx_->create_mesh(data, "procedural");
    if (!g) {
        GAMUT_LOG_ERROR("runtime", "procedural mesh {}: {}", mesh.id, g.error().message);
        entry.failed = true;
        return nullptr;
    }
    entry.mesh = *g;
    return &entry.mesh;
}

void GpuAssetCache::drop_morphed(const Uuid* model) {
    for (auto it = morphed_.begin(); it != morphed_.end();) {
        if (model && it->second.model != *model) {
            ++it;
            continue;
        }
        if (it->second.gpu.valid()) ctx_->destroy_vertex_variant(it->second.gpu);
        it = morphed_.erase(it);
    }
}

const render::GpuMesh* GpuAssetCache::morphed(std::uint64_t key, const Uuid& model_id, const GpuModel& model, std::uint32_t mesh,
                                              std::span<const float> weights, std::span<const math::Vec3> pose_offsets,
                                              std::uint64_t pose_signature) {
    if (mesh >= model.meshes.size() || mesh >= model.cpu.meshes.size()) return nullptr;
    const assets::ModelMesh& cm = model.cpu.meshes[mesh];
    const render::MeshData& base = cm.data;
    const bool posed = pose_signature != 0 && !pose_offsets.empty() && cm.pose_positions.size() == base.vertices.size();
    if (!posed) pose_signature = 0;
    if ((base.morphs.empty() && !posed) || base.vertices.size() != model.meshes[mesh].vertex_count) return nullptr;
    // Nothing weighted moves a vertex of this primitive (all zero, or only targets other primitives
    // of the glTF mesh use) and no pose correction: draw the base mesh, without copying it (ADR-0222).
    if (!posed && !render::morphs_active(base, weights)) {
        if (auto old = morphed_.find(key); old != morphed_.end()) {
            if (old->second.gpu.valid()) ctx_->destroy_vertex_variant(old->second.gpu);
            morphed_.erase(old);
        }
        return nullptr;
    }
    auto [it, inserted] = morphed_.try_emplace(key);
    MorphEntry& e = it->second;
    e.last_used = procedural_clock_;
    if (!inserted && (e.model != model_id || e.mesh != mesh)) {
        if (e.gpu.valid()) ctx_->destroy_vertex_variant(e.gpu);
        e = MorphEntry{.last_used = procedural_clock_};
    }
    const std::size_t n = std::min(weights.size(), base.morphs.size());
    const bool same = e.gpu.valid() && e.weights.size() == n && e.pose == pose_signature &&
                      std::equal(e.weights.begin(), e.weights.end(), weights.begin());
    if (same) return &e.gpu;
    if (!render::apply_morphs(base, weights.first(n), morph_scratch_)) {
        if (!posed) {
            if (e.gpu.valid()) ctx_->destroy_vertex_variant(e.gpu); // all zero: the base mesh is exact
            morphed_.erase(it);
            return nullptr;
        }
        morph_scratch_.assign(base.vertices.begin(), base.vertices.end());
    }
    // Pose correctives (ADR-1378) in the bind frame, before skinning, like the morph targets.
    if (posed) assets::apply_pose_offsets(morph_scratch_, cm.pose_positions, pose_offsets);
    math::Aabb bounds;
    for (const render::Vertex3D& v : morph_scratch_) bounds.expand(v.position);
    if (e.gpu.valid()) {
        if (auto st = ctx_->update_vertex_variant(e.gpu, morph_scratch_); !st) {
            GAMUT_LOG_ERROR("runtime", "morph upload: {}", st.error().message);
            return nullptr;
        }
    } else {
        auto g = ctx_->create_vertex_variant(model.meshes[mesh], morph_scratch_, "morphed");
        if (!g) {
            GAMUT_LOG_ERROR("runtime", "morph upload: {}", g.error().message);
            morphed_.erase(it);
            return nullptr;
        }
        e.gpu = *g;
        e.model = model_id;
        e.mesh = mesh;
    }
    e.gpu.bounds = bounds;
    e.weights.assign(weights.begin(), weights.begin() + static_cast<std::ptrdiff_t>(n));
    e.pose = pose_signature;
    ++morph_uploads_;
    return &e.gpu;
}

void GpuAssetCache::collect_procedural(std::uint32_t keep_frames) {
    ++procedural_clock_;
    for (auto it = morphed_.begin(); it != morphed_.end();) {
        if (it->second.last_used + keep_frames < procedural_clock_) {
            if (it->second.gpu.valid()) ctx_->destroy_vertex_variant(it->second.gpu);
            it = morphed_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = procedural_.begin(); it != procedural_.end();) {
        if (it->second.last_used + keep_frames < procedural_clock_) {
            if (it->second.mesh.valid()) ctx_->destroy(it->second.mesh);
            it = procedural_.erase(it);
        } else {
            ++it;
        }
    }
}

const render::GpuMesh* GpuAssetCache::primitive(std::string_view name) {
    if (const auto it = primitives_.find(name); it != primitives_.end()) return &it->second;
    const std::string key(name);
    render::MeshData data = primitive_mesh_data(key); // shared with lightmap baking (same fingerprint)
    if (data.indices.empty()) return nullptr;
    auto g = ctx_->create_mesh(data, key);
    if (!g) {
        GAMUT_LOG_ERROR("runtime", "primitive '{}': {}", key, g.error().message);
        return nullptr;
    }
    return &primitives_.emplace(key, *g).first->second;
}

rhi::TextureHandle GpuAssetCache::lightmap(std::string_view path) {
    const std::string key(path);
    if (const auto it = lightmaps_.find(key); it != lightmaps_.end()) return it->second.texture;
    LightmapEntry& entry = lightmaps_[key]; // cached even when it fails, so a bad file is read once
    if (!db_) {
        GAMUT_LOG_ERROR("runtime", "lightmap '{}': no asset database to resolve it", key);
        return {};
    }
    // Scene data names the file: keep it inside the project (no absolute paths, no "..").
    const fs::Path rel(key);
    if (rel.is_absolute() || rel.has_root_name() || std::any_of(rel.begin(), rel.end(), [](const fs::Path& c) { return c == ".."; })) {
        GAMUT_LOG_ERROR("runtime", "lightmap '{}': must be a project-relative path", key);
        return {};
    }
    auto bytes = fs::read_binary(db_->project_root() / key, 1ull << 30);
    if (!bytes) {
        GAMUT_LOG_WARN("runtime", "lightmap '{}': {} (bake lighting to create it)", key, bytes.error().message);
        return {};
    }
    auto file = render::decode_lightmap_file(*bytes);
    if (!file) {
        GAMUT_LOG_ERROR("runtime", "lightmap '{}': {}", key, file.error().message);
        return {};
    }
    auto tex = ctx_->create_lightmap_texture(file->atlas, key);
    if (!tex) {
        GAMUT_LOG_ERROR("runtime", "lightmap '{}': {}", key, tex.error().message);
        return {};
    }
    entry.texture = *tex;
    if (!file->direction.empty()) {
        auto dir = ctx_->create_lightmap_direction_texture(file->direction, key + "#direction");
        if (dir) entry.direction = *dir;
        else GAMUT_LOG_WARN("runtime", "lightmap '{}': {} (normal maps will not shade baked light)", key, dir.error().message);
    }
    entry.shadowmask_direction = file->shadowmask_direction;
    if (!file->probes.empty()) {
        render::IrradianceGrid grid;
        grid.bounds = file->probes.bounds;
        grid.counts = file->probes.counts;
        auto vol = render::IrradianceVolume::create(*ctx_, grid);
        if (vol && (*vol)->grid().counts == grid.counts) {
            for (std::uint32_t i = 0; i < file->probes.probe_count(); ++i) {
                if (!file->probes.valid[i]) continue;
                render::SphericalHarmonics9 sh;
                for (std::size_t k = 0; k < 9; ++k) sh.coefficients[k] = file->probes.sh[i][k];
                (*vol)->set_probe(i, sh);
                // Probe sun occlusion (ADR-0136); only meaningful with the shadowmask direction.
                if (file->probes.sun.size() == file->probes.sh.size() && math::length(file->shadowmask_direction) > 0.5f)
                    (*vol)->set_probe_sun(i, file->probes.sun[i]);
            }
            if (const Status st = (*vol)->upload(); st.ok()) entry.probes = std::move(*vol);
            else GAMUT_LOG_WARN("runtime", "lightmap '{}' probes: {}", key, st.error().message);
        } else {
            GAMUT_LOG_WARN("runtime", "lightmap '{}': {} (dynamic objects keep sky ambient)", key,
                            vol ? std::string("probe grid rejected") : vol.error().message);
        }
    }
    entry.entries = std::move(file->entries);
    return entry.texture;
}

const render::IrradianceVolume* GpuAssetCache::lightmap_probes(std::string_view path) {
    if (!lightmap(path).valid()) return nullptr;
    const auto& probes = lightmaps_.find(std::string(path))->second.probes;
    return probes && probes->valid_count() > 0 ? probes.get() : nullptr;
}

math::Vec3 GpuAssetCache::lightmap_shadowmask_direction(std::string_view path) {
    if (!lightmap(path).valid()) return {0, 0, 0};
    return lightmaps_.find(std::string(path))->second.shadowmask_direction;
}

rhi::TextureHandle GpuAssetCache::lightmap_direction(std::string_view path) {
    if (!lightmap(path).valid()) return {};
    return lightmaps_.find(std::string(path))->second.direction;
}

GpuAssetCache::LightmappedMesh GpuAssetCache::lightmapped_mesh(std::string_view path, scene::Scene& scene, scene::Entity entity) {
    if (!lightmap(path).valid()) return {};
    LightmapEntry& lm = lightmaps_.find(std::string(path))->second;
    const Uuid id = scene.uuid(entity);
    if (id.is_nil()) return {};
    auto [it, inserted] = lm.meshes.try_emplace(id);
    if (!inserted) return it->second ? *it->second : LightmappedMesh{};
    const auto e = std::find_if(lm.entries.begin(), lm.entries.end(), [&](const render::LightmapFileEntry& x) { return x.entity == id; });
    if (e == lm.entries.end()) {
        GAMUT_LOG_WARN("runtime", "lightmap '{}' has no bake for entity {}: bake lighting again", path, id.to_string());
        return {};
    }
    auto data = static_mesh_data(scene, entity, db_);
    if (!data) {
        GAMUT_LOG_WARN("runtime", "lightmap '{}', entity {}: {}", path, id.to_string(), data.error().message);
        return {};
    }
    const auto* wt = scene.world().get<scene::WorldTransform>(entity);
    if (!wt || scene_lightmap_fingerprint(*data, wt->matrix) != e->mesh_fingerprint) {
        GAMUT_LOG_WARN("runtime", "lightmap '{}': entity {} moved or its mesh changed since it was baked; bake lighting again", path,
                        id.to_string());
        return {};
    }
    // A congruent copy already uploaded (same geometry, uvs shifted by a constant): draw that mesh
    // with this instance's offset so the copies batch (ADR-0135).
    // Every vertex attribute counts (texture uvs, tangents, colours), not only the geometry.
    std::uint64_t geometry = 1469598103934665603ull;
    const auto hash_bytes = [&](const void* p, std::size_t n) {
        const auto* b = static_cast<const unsigned char*>(p);
        for (std::size_t i = 0; i < n; ++i) geometry = (geometry ^ b[i]) * 1099511628211ull;
    };
    hash_bytes(data->vertices.data(), data->vertices.size() * sizeof(render::Vertex3D));
    hash_bytes(data->indices.data(), data->indices.size() * sizeof(std::uint32_t));
    for (const auto& sh : lm.shared) {
        if (sh->geometry != geometry) continue;
        if (const auto off = render::lightmap_uv_offset(lm.entries[sh->entry].unwrap, e->unwrap)) {
            it->second = LightmappedMesh{&sh->gpu, *off};
            return *it->second;
        }
    }
    auto g = ctx_->create_lightmapped_mesh(*data, e->unwrap, "lightmapped");
    if (!g) {
        GAMUT_LOG_ERROR("runtime", "lightmap '{}', entity {}: {}", path, id.to_string(), g.error().message);
        return {};
    }
    auto sh = std::make_unique<LightmapEntry::Shared>();
    sh->gpu = *g;
    sh->geometry = geometry;
    sh->entry = static_cast<std::size_t>(e - lm.entries.begin());
    it->second = LightmappedMesh{&sh->gpu, {}};
    lm.shared.push_back(std::move(sh));
    return *it->second;
}

std::size_t GpuAssetCache::lightmapped_mesh_count() const noexcept {
    std::size_t n = 0;
    for (const auto& [path, lm] : lightmaps_) n += lm.shared.size();
    return n;
}

void GpuAssetCache::evict_lightmaps() {
    for (auto& [path, lm] : lightmaps_) {
        if (lm.texture.valid()) ctx_->device().destroy(lm.texture);
        if (lm.direction.valid()) ctx_->device().destroy(lm.direction);
        lm.probes.reset();
        for (auto& sh : lm.shared) ctx_->destroy(sh->gpu);
    }
    lightmaps_.clear();
}

static_assert(static_cast<int>(gameplay::EnvironmentComponent::Tonemapper::Reinhard) ==
              static_cast<int>(render::Tonemapper::Reinhard));
static_assert(static_cast<int>(gameplay::EnvironmentComponent::Tonemapper::Agx) == static_cast<int>(render::Tonemapper::Agx));
static_assert(static_cast<int>(gameplay::EnvironmentComponent::Tonemapper::Neutral) ==
              static_cast<int>(render::Tonemapper::Neutral));

void apply_wind_sources(scene::Scene& scene, math::Vec3 camera_position, render::Environment& env) {
    using scene::WorldTransform;
    auto& w = scene.world();
    const auto finite = [](float v, float fallback) { return std::isfinite(v) ? v : fallback; };
    struct Ranked {
        float distance;
        render::WindZoneData zone;
    };
    std::vector<Ranked> spheres;
    float gust = 0.0f, gust_frequency = 0.0f, gust_size = 0.0f;
    bool has_gust = false;
    w.each<gameplay::WindZoneComponent, WorldTransform>([&](const gameplay::WindZoneComponent& z, const WorldTransform& wt) {
        if (!z.enabled) return;
        const float main = std::clamp(finite(z.main, 0.0f), -100.0f, 100.0f);
        const float pulse = std::clamp(finite(z.pulse_magnitude, 0.0f), 0.0f, 1.0f);
        const float freq = std::clamp(finite(z.pulse_frequency, 0.0f), 0.0f, 10.0f);
        const float turb = std::clamp(finite(z.turbulence, 0.0f), 0.0f, 10.0f);
        if (z.mode == gameplay::WindZoneMode::Directional) {
            const math::Vec3 f = wt.matrix.transform_vector({0, 0, -1});
            const float len = math::length(f);
            if (len > 1e-6f) env.wind = env.wind + f * (main / len);
            // The strongest directional zone sets the gusts (Unity blends them all the same way).
            if (pulse > 0.0f && (!has_gust || pulse > gust)) {
                has_gust = true;
                gust = pulse;
                gust_frequency = freq;
                gust_size = 30.0f / (1.0f + turb);
            }
            return;
        }
        render::WindZoneData d;
        d.position = wt.matrix.transform_point({});
        d.radius = std::clamp(finite(z.radius, 20.0f), 0.1f, 10000.0f);
        d.main = main;
        d.turbulence = turb;
        d.pulse_magnitude = pulse;
        d.pulse_frequency = freq;
        // Rank by distance to the zone's edge: the camera inside a big zone keeps it.
        spheres.push_back({std::max(math::length(d.position - camera_position) - d.radius, 0.0f), d});
    });
    env.wind = {std::clamp(env.wind.x, -100.0f, 100.0f), std::clamp(env.wind.y, -100.0f, 100.0f), std::clamp(env.wind.z, -100.0f, 100.0f)};
    if (has_gust) {
        env.wind_gust = gust;
        env.wind_gust_frequency = gust_frequency;
        env.wind_gust_size = gust_size;
    }
    const auto by_distance = [](const auto& a, const auto& b) { return a.distance < b.distance; };
    const std::size_t nz = std::min(spheres.size(), render::kMaxWindZones);
    std::partial_sort(spheres.begin(), spheres.begin() + static_cast<std::ptrdiff_t>(nz), spheres.end(), by_distance);
    env.wind_zone_count = static_cast<std::uint32_t>(nz);
    for (std::size_t i = 0; i < nz; ++i) env.wind_zones[i] = spheres[i].zone;

    struct RankedBender {
        float distance;
        render::FoliageBender bender;
    };
    std::vector<RankedBender> benders;
    w.each<gameplay::FoliageBenderComponent, WorldTransform>([&](const gameplay::FoliageBenderComponent& b, const WorldTransform& wt) {
        if (!b.enabled) return;
        render::FoliageBender fb;
        fb.position = wt.matrix.transform_point({});
        if (!std::isfinite(fb.position.x) || !std::isfinite(fb.position.y) || !std::isfinite(fb.position.z)) return;
        fb.radius = std::clamp(finite(b.radius, 0.6f), 0.05f, 20.0f);
        benders.push_back({math::length(fb.position - camera_position), fb});
    });
    const std::size_t nb = std::min(benders.size(), render::kMaxFoliageBenders);
    std::partial_sort(benders.begin(), benders.begin() + static_cast<std::ptrdiff_t>(nb), benders.end(), by_distance);
    env.foliage_bender_count = static_cast<std::uint32_t>(nb);
    for (std::size_t i = 0; i < nb; ++i) env.foliage_benders[i] = benders[i].bender;
}

void apply_environment(const gameplay::EnvironmentComponent& e, render::Environment& env, render::DirectionalLight& sun) {
    env.sky_zenith = e.sky_zenith;
    env.sky_horizon = e.sky_horizon;
    env.ground = e.ground;
    env.ambient_intensity = std::max(e.ambient_intensity, 0.0f);
    env.draw_sky = e.draw_sky;
    env.clear_color = e.clear_color;
    env.tonemap = true;
    env.tonemapper = static_cast<render::Tonemapper>(e.tonemapper);
    env.exposure = std::max(e.exposure, 0.0f);
    env.exposure_compensation = e.exposure_compensation;
    env.auto_exposure = e.auto_exposure;
    env.auto_exposure_min_ev = e.auto_exposure_min_ev;
    env.auto_exposure_max_ev = std::max(e.auto_exposure_min_ev, e.auto_exposure_max_ev);
    env.saturation = std::max(e.saturation, 0.0f);
    env.contrast = std::max(e.contrast, 0.0f);
    env.vignette = std::clamp(e.vignette, 0.0f, 1.0f);
    env.lens_distortion = std::clamp(e.lens_distortion, -1.0f, 1.0f);
    env.chromatic_aberration = std::clamp(e.chromatic_aberration, 0.0f, 1.0f);
    env.film_grain = std::clamp(e.film_grain, 0.0f, 1.0f);
    env.white_balance = std::isfinite(e.white_balance) ? std::clamp(e.white_balance, 1667.0f, 25000.0f) : 6500.0f;
    env.white_balance_tint = std::isfinite(e.white_balance_tint) ? std::clamp(e.white_balance_tint, -1.0f, 1.0f) : 0.0f;
    env.bloom_intensity = std::max(e.bloom_intensity, 0.0f);
    env.bloom_threshold = std::max(e.bloom_threshold, 0.0f);
    env.ao_intensity = std::max(e.ao_intensity, 0.0f);
    env.ao_radius = std::max(e.ao_radius, 0.0f);
    {
        const math::Vec3 w = e.wind;
        const bool ok = std::isfinite(w.x) && std::isfinite(w.y) && std::isfinite(w.z);
        env.wind = ok ? math::Vec3{std::clamp(w.x, -50.0f, 50.0f), std::clamp(w.y, -50.0f, 50.0f), std::clamp(w.z, -50.0f, 50.0f)}
                      : math::Vec3{};
    }
    env.contact_shadow_length = std::isfinite(e.contact_shadow_length) ? std::clamp(e.contact_shadow_length, 0.0f, 10.0f) : 0.0f;
    env.contact_shadow_thickness =
        std::isfinite(e.contact_shadow_thickness) ? std::clamp(e.contact_shadow_thickness, 0.01f, 10.0f) : 0.25f;
    sun.shadow_distance = std::max(e.shadow_distance, 1.0f);
    env.fog_mode = static_cast<render::FogMode>(e.fog);
    env.fog_color = e.fog_color;
    env.fog_start = std::max(e.fog_start, 0.0f);
    env.fog_end = std::max(e.fog_end, env.fog_start);
    env.fog_density = std::max(e.fog_density, 0.0f);
    env.fog_max_opacity = std::clamp(e.fog_max_opacity, 0.0f, 1.0f);
    env.fog_from_environment = e.fog_from_sky;
    env.coverage_amount = std::clamp(e.coverage_amount, 0.0f, 1.0f);
    env.coverage_color = e.coverage_color;
    env.coverage_roughness = e.coverage_roughness;
    env.coverage_slope = e.coverage_slope;
    // environment_map (an asset) is resolved by extract_scene through the GpuAssetCache.
    env.environment_intensity = std::isfinite(e.environment_intensity) ? std::max(e.environment_intensity, 0.0f) : 1.0f;
    env.environment_rotation = std::isfinite(e.environment_rotation) ? math::radians(e.environment_rotation) : 0.0f;
    env.sky_blur = std::isfinite(e.sky_blur) ? std::clamp(e.sky_blur, 0.0f, 1.0f) : 0.0f;
    const auto fin = [](float v, float fallback) { return std::isfinite(v) ? v : fallback; };
    render::VolumetricFog& vf = env.volumetric_fog;
    vf.enabled = e.volumetric_fog;
    vf.density = std::max(fin(e.volumetric_density, 0.0f), 0.0f);
    vf.height = fin(e.volumetric_height, 0.0f);
    vf.height_falloff = std::max(fin(e.volumetric_falloff, 0.0f), 0.0f);
    vf.albedo = e.volumetric_albedo;
    vf.anisotropy = std::clamp(fin(e.volumetric_anisotropy, 0.0f), -0.95f, 0.95f);
    vf.distance = std::clamp(fin(e.volumetric_distance, 80.0f), 8.0f, 1000.0f);
    vf.sun_intensity = std::max(fin(e.volumetric_sun, 1.0f), 0.0f);
    vf.ambient_intensity = std::max(fin(e.volumetric_ambient, 1.0f), 0.0f);
    vf.local_light_intensity = std::max(fin(e.volumetric_local_lights, 1.0f), 0.0f);
    vf.temporal = std::clamp(fin(e.volumetric_temporal, 0.9f), 0.0f, 0.98f);
    vf.noise = std::clamp(fin(e.volumetric_noise, 0.0f), 0.0f, 1.0f);
    vf.noise_scale = std::clamp(fin(e.volumetric_noise_scale, 6.0f), 0.25f, 1000.0f);
    vf.wind = {fin(e.volumetric_wind.x, 0.0f), fin(e.volumetric_wind.y, 0.0f), fin(e.volumetric_wind.z, 0.0f)};
    vf.self_shadow = std::clamp(fin(e.volumetric_self_shadow, 0.0f), 0.0f, 4.0f);
    render::VolumetricClouds& vc = env.clouds;
    vc.enabled = e.clouds;
    vc.coverage = std::clamp(fin(e.cloud_coverage, 0.5f), 0.0f, 1.0f);
    vc.density = std::max(fin(e.cloud_density, 0.03f), 0.0f);
    vc.bottom = fin(e.cloud_bottom, 1500.0f);
    vc.top = vc.bottom + std::max(fin(e.cloud_thickness, 2000.0f), 10.0f);
    vc.shape_size = std::max(fin(e.cloud_size, 4000.0f), 10.0f);
    vc.detail_size = vc.shape_size * 0.15f;
    vc.detail = std::clamp(fin(e.cloud_detail, 0.35f), 0.0f, 1.0f);
    vc.wind = {fin(e.cloud_wind.x, 0.0f), fin(e.cloud_wind.y, 0.0f), fin(e.cloud_wind.z, 0.0f)};
    vc.anisotropy = std::clamp(fin(e.cloud_anisotropy, 0.6f), 0.0f, 0.95f);
    vc.sun_intensity = std::max(fin(e.cloud_sun, 1.0f), 0.0f);
    vc.ambient_intensity = std::max(fin(e.cloud_ambient, 1.0f), 0.0f);
    vc.distance = std::clamp(fin(e.cloud_distance, 30000.0f), 100.0f, 200000.0f);
    vc.shadow_strength = std::clamp(fin(e.cloud_shadows, 1.0f), 0.0f, 1.0f);
    render::Precipitation& pr = env.precipitation;
    pr.type = static_cast<render::PrecipitationType>(e.precipitation);
    pr.intensity = std::clamp(fin(e.precipitation_intensity, 1.0f), 0.0f, 1.0f);
    pr.wind = {fin(e.precipitation_wind.x, 0.0f), fin(e.precipitation_wind.y, 0.0f), fin(e.precipitation_wind.z, 0.0f)};
    pr.radius = std::clamp(fin(e.precipitation_radius, 15.0f), 2.0f, 100.0f);
    pr.size = std::clamp(fin(e.precipitation_size, 0.0f), 0.0f, 1.0f);
    pr.fall_speed = std::clamp(fin(e.precipitation_speed, 0.0f), 0.0f, 100.0f);
    pr.color = e.precipitation_color;
    pr.opacity = std::clamp(fin(e.precipitation_opacity, 0.0f), 0.0f, 1.0f);
    pr.brightness = std::max(fin(e.precipitation_brightness, 1.0f), 0.0f);
    env.wetness = std::clamp(fin(e.wetness, 0.0f), 0.0f, 1.0f);
    env.puddles = std::clamp(fin(e.puddles, 0.0f), 0.0f, 1.0f);
    env.puddle_size = std::clamp(fin(e.puddle_size, 3.0f), 0.25f, 100.0f);
    pr.ripples = std::clamp(fin(e.precipitation_ripples, 1.0f), 0.0f, 1.0f);
    pr.splashes = std::clamp(fin(e.precipitation_splashes, 1.0f), 0.0f, 1.0f);
}
static_assert(static_cast<int>(gameplay::EnvironmentComponent::Precipitation::Snow) == static_cast<int>(render::PrecipitationType::Snow));
static_assert(static_cast<int>(gameplay::EnvironmentComponent::Fog::ExponentialSquared) ==
              static_cast<int>(render::FogMode::ExponentialSquared));

namespace {

// Per-axis scale of a world matrix (its column lengths).
math::Vec3 axis_scale(const math::Mat4& m) noexcept {
    return {math::length(m[0].xyz()), math::length(m[1].xyz()), math::length(m[2].xyz())};
}

// Joint entities of skeletons, cached per (skeleton root, model) in a scene resource and
// re-resolved when an entity dies or is renamed.
struct SkinBindings {
    struct Entry {
        Entity root;
        Uuid model;
        std::vector<Entity> nodes;
    };
    std::unordered_map<std::uint64_t, Entry> entries;
};

const std::vector<Entity>& skeleton_nodes(Scene& scene, Entity root, const Uuid& model_uuid, const GpuModel& model) {
    auto* res = scene.world().resource<SkinBindings>();
    if (!res) res = &scene.world().set_resource<SkinBindings>();
    if (res->entries.size() > 4096) res->entries.clear(); // bound memory for scenes that churn characters
    const std::uint64_t key = root.bits() * 0x9e3779b97f4a7c15ull ^ UuidHash{}(model_uuid);
    auto& entry = res->entries[key];
    bool valid = entry.root == root && entry.model == model_uuid && entry.nodes.size() == model.skeleton.size();
    for (std::size_t i = 0; valid && i < entry.nodes.size(); ++i) {
        const Entity e = entry.nodes[i];
        if (e == Entity{}) continue;
        const auto* n = scene.world().alive(e) ? scene.world().get<Name>(e) : nullptr;
        valid = n && n->value == model.skeleton[i].name && scene.is_descendant(e, root);
    }
    if (!valid) {
        entry.root = root;
        entry.model = model_uuid;
        entry.nodes = animation::bind_nodes(scene, root, model.skeleton);
    }
    return entry.nodes;
}

} // namespace

// Skin matrices of a skinned mesh entity for CPU work on its vertices (strand roots, ADR-0974):
// joint j maps bind-space (mesh-space) positions to world space, exactly as the GPU palette of
// draw_renderer does before its inverse-model factor. Unbound joints keep the entity's transform.
bool groom_skin_matrices(Scene& scene, Entity entity, const Uuid& model_uuid, const GpuModel& model, std::uint32_t skin_index,
                         const Uuid& skeleton, std::vector<math::Mat4>& out) {
    auto& w = scene.world();
    if (skin_index >= model.cpu.skins.size()) return false;
    const auto* wt = w.get<WorldTransform>(entity);
    const Entity root = scene.find(skeleton);
    if (!wt || root == Entity{}) return false;
    const assets::ModelSkin& skin = model.cpu.skins[skin_index];
    const auto& nodes = skeleton_nodes(scene, root, model_uuid, model);
    const auto* body = w.get<animation::BodySkinComponent>(root);
    out.resize(skin.joints.size());
    for (std::size_t j = 0; j < skin.joints.size(); ++j) {
        const std::uint32_t node = skin.joints[j];
        const Entity je = node < nodes.size() ? nodes[node] : Entity{};
        const auto* jw = je != Entity{} ? w.get<WorldTransform>(je) : nullptr;
        math::Mat4 m = jw ? jw->matrix * skin.inverse_bind[j] : wt->matrix;
        if (jw && body && node < body->skin.size() && node < body->joints.size() && body->joints[node] == je)
            m = jw->matrix * body->skin[node] * skin.inverse_bind[j];
        out[j] = m;
    }
    return true;
}

// Morph weights with the skin's corrective shapes (ADR-0220) added, as the mesh renderer computes
// them before drawing: the drivers read the posed joints' local rotations. False when the skin has
// no correctives (then `out` is untouched).
bool groom_corrective_weights(Scene& scene, const Uuid& model_uuid, const GpuModel& model, std::uint32_t skin_index,
                              std::uint32_t mesh_index, const Uuid& skeleton, std::span<const float> base, std::vector<float>& out) {
    if (skin_index >= model.cpu.skins.size() || mesh_index >= model.cpu.meshes.size()) return false;
    const assets::ModelSkin& skin = model.cpu.skins[skin_index];
    if (skin.correctives.empty()) return false;
    const Entity root = scene.find(skeleton);
    if (root == Entity{}) return false;
    auto& w = scene.world();
    const auto& nodes = skeleton_nodes(scene, root, model_uuid, model);
    const auto local = [&](std::uint32_t node) {
        const Entity je = node < nodes.size() ? nodes[node] : Entity{};
        const auto* t = je != Entity{} ? w.get<scene::Transform>(je) : nullptr;
        return t ? t->rotation : model.cpu.nodes[node].rotation;
    };
    (void)assets::corrective_mesh_weights(model.cpu, skin, model.cpu.meshes[mesh_index].data, base, local, out);
    return true;
}

namespace {
// Captures stale probes (within the per-frame budget) and hands every captured probe to the
// renderer. Captures see the scene without probes (one reflection bounce).
void apply_reflection_probes(Scene& scene, GpuAssetCache& assets, render::SceneRenderer& renderer,
                             const SceneViewSettings& settings, ExtractStats& stats) {
    auto& w = scene.world();
    struct Found {
        std::uint64_t key;
        gameplay::ReflectionProbeComponent probe;
        math::Vec3 center, capture;
    };
    std::vector<Found> found;
    w.each<gameplay::ReflectionProbeComponent, WorldTransform>(
        [&](Entity e, const gameplay::ReflectionProbeComponent& p, const WorldTransform& wt) {
            const math::Vec3 c = wt.matrix.transform_point({});
            found.push_back({e.bits(), p, c, c + p.capture_offset});
        });
    auto& captures = assets.probe_captures();
    for (auto& [key, entry] : captures) entry.seen = false;
    std::uint32_t budget = assets.probe_captures_per_frame();
    for (const Found& f : found) {
        auto& entry = captures[f.key];
        entry.seen = true;
        const std::uint32_t res = std::clamp(f.probe.resolution, 16u, 512u);
        const bool stale = !entry.map || entry.revision != f.probe.revision || entry.resolution != res ||
                           math::length(entry.position - f.capture) > 0.01f;
        if (stale && budget > 0) {
            --budget;
            auto r = assets.probe_renderer();
            if (!r) {
                GAMUT_LOG_ERROR("runtime", "reflection probe renderer: {}", r.error().message);
                continue;
            }
            assets.set_capturing_probes(true);
            auto img = render::capture_equirect(assets.context(), **r, f.capture, res,
                                                [&](render::SceneRenderer& pr, const render::Camera3D& cam) {
                                                    (void)extract_scene(scene, assets, pr, settings, &cam);
                                                });
            assets.set_capturing_probes(false);
            if (!img) {
                GAMUT_LOG_ERROR("runtime", "reflection probe capture: {}", img.error().message);
                continue;
            }
            render::EnvironmentBakeSettings bake = assets.environment_bake();
            bake.cube_size = res;
            auto map = render::EnvironmentMap::create(assets.context(), *img, bake);
            if (!map) {
                GAMUT_LOG_ERROR("runtime", "reflection probe bake: {}", map.error().message);
                continue;
            }
            entry.map = std::move(*map);
            entry.position = f.capture;
            entry.revision = f.probe.revision;
            entry.resolution = res;
            assets.note_probe_capture();
        }
        if (!entry.map) continue;
        render::ReflectionProbe rp;
        rp.map = entry.map.get();
        const math::Vec3 half = math::Vec3{std::abs(f.probe.size.x), std::abs(f.probe.size.y), std::abs(f.probe.size.z)} * 0.5f;
        rp.box.min = f.center - half;
        rp.box.max = f.center + half;
        rp.position = entry.position;
        rp.intensity = std::isfinite(f.probe.intensity) ? std::max(f.probe.intensity, 0.0f) : 1.0f;
        renderer.add_reflection_probe(rp);
        ++stats.reflection_probes;
    }
    std::erase_if(captures, [](const auto& kv) { return !kv.second.seen; });
}

// Advances stale irradiance bakes (within the per-frame probe budget) and binds the volume that
// contains the camera (the smallest one when several do), else the nearest. Bake captures see the
// scene without probes or volumes; bounce passes add the volume being baked (ADR-0056).
void apply_irradiance_volumes(Scene& scene, GpuAssetCache& assets, render::SceneRenderer& renderer,
                              const SceneViewSettings& settings, math::Vec3 eye, ExtractStats& stats,
                              const render::IrradianceVolume* baked) {
    auto& w = scene.world();
    auto& bakes = assets.irradiance_bakes();
    for (auto& [key, entry] : bakes) entry.seen = false;
    // Tiers without irradiance volumes (Low) never draw hand-placed ones, so they are not captured
    // either; the lightmap's baked probes below still light dynamic objects (ADR-0138).
    std::uint32_t budget = renderer.settings().irradiance_volumes ? assets.irradiance_probes_per_frame() : 0u;
    const render::IrradianceVolume* best = nullptr;
    float best_score = 0.0f, best_intensity = 1.0f, best_offset = 0.0f;
    bool best_inside = false;
    w.each<gameplay::IrradianceVolumeComponent, WorldTransform>(
        [&](Entity e, const gameplay::IrradianceVolumeComponent& v, const WorldTransform& wt) {
            auto& entry = bakes[e.bits()];
            entry.seen = true;
            const math::Vec3 c = wt.matrix.transform_point({});
            const auto finite = [](float f, float d) { return std::isfinite(f) ? std::abs(f) : d; };
            const math::Vec3 size{std::max(finite(v.size.x, 1.0f), 0.1f), std::max(finite(v.size.y, 1.0f), 0.1f),
                                  std::max(finite(v.size.z, 1.0f), 0.1f)};
            render::IrradianceGrid grid;
            grid.bounds = {c - size * 0.5f, c + size * 0.5f};
            grid.counts = render::irradiance_counts_for(size, finite(v.spacing, 2.5f));
            grid = grid.sanitized();
            const std::uint32_t res = std::clamp(v.resolution, 16u, 128u), bounces = std::clamp(v.bounces, 1u, 4u);
            const float offset = std::clamp(finite(v.normal_offset, 0.0f), 0.0f, 4.0f);
            const float intensity = std::isfinite(v.intensity) ? std::max(v.intensity, 0.0f) : 1.0f;
            const bool moved = math::length(entry.grid.bounds.min - grid.bounds.min) > 0.01f ||
                               math::length(entry.grid.bounds.max - grid.bounds.max) > 0.01f || entry.grid.counts != grid.counts;
            const bool stale = moved || entry.revision != v.revision || entry.resolution != res || entry.bounces != bounces ||
                               std::abs(entry.normal_offset - offset) > 1e-4f;
            if (stale || (!entry.active && !entry.pending)) {
                if (moved) entry.active.reset(); // old probes would light the wrong place
                entry.grid = grid;
                entry.revision = v.revision;
                entry.resolution = res;
                entry.bounces = bounces;
                entry.normal_offset = offset;
                entry.baker.reset();
                entry.refresher.reset();
                auto vol = render::IrradianceVolume::create(assets.context(), grid);
                if (!vol) {
                    GAMUT_LOG_ERROR("runtime", "irradiance volume: {}", vol.error().message);
                    entry.pending.reset();
                    return;
                }
                entry.pending = std::move(*vol);
            }
            if (entry.pending && budget > 0) {
                auto r = assets.probe_renderer();
                if (!r) {
                    GAMUT_LOG_ERROR("runtime", "irradiance probe renderer: {}", r.error().message);
                } else {
                    render::IrradianceBakeSettings bs;
                    bs.face_size = res;
                    bs.bounces = bounces;
                    bs.intensity = intensity;
                    bs.normal_offset = offset;
                    const std::uint32_t before = entry.baker.probes_baked();
                    assets.set_capturing_probes(true);
                    const Status st = entry.baker.step(assets.context(), **r, *entry.pending,
                                                       [&](render::SceneRenderer& pr, const render::Camera3D& cam) {
                                                           (void)extract_scene(scene, assets, pr, settings, &cam);
                                                       },
                                                       bs, budget);
                    assets.set_capturing_probes(false);
                    const std::uint32_t done = entry.baker.probes_baked() - before;
                    budget -= std::min(budget, done);
                    stats.irradiance_probes_baked += done;
                    if (!st.ok()) {
                        GAMUT_LOG_ERROR("runtime", "irradiance bake: {}", st.error().message);
                        entry.pending.reset();
                    } else if (entry.baker.done()) {
                        entry.active = std::move(entry.pending);
                        assets.note_irradiance_bake();
                    }
                }
            }
            // Dynamic volumes keep refreshing the finished bake (ADR-0057).
            if (v.dynamic && entry.active && !entry.pending && budget > 0 && renderer.settings().dynamic_gi) {
                if (auto r = assets.probe_renderer()) {
                    render::IrradianceBakeSettings bs;
                    bs.face_size = res;
                    bs.intensity = intensity;
                    bs.normal_offset = offset;
                    const std::uint64_t before = entry.refresher.probes_refreshed();
                    assets.set_capturing_probes(true);
                    const Status st = entry.refresher.step(assets.context(), **r, *entry.active,
                                                           [&](render::SceneRenderer& pr, const render::Camera3D& cam) {
                                                               (void)extract_scene(scene, assets, pr, settings, &cam);
                                                           },
                                                           bs, budget, v.dynamic_blend);
                    assets.set_capturing_probes(false);
                    const auto done = static_cast<std::uint32_t>(entry.refresher.probes_refreshed() - before);
                    budget -= std::min(budget, done);
                    stats.irradiance_probes_refreshed += done;
                    if (!st.ok()) GAMUT_LOG_ERROR("runtime", "irradiance refresh: {}", st.error().message);
                }
            }
            // While nothing has finished yet, the partially baked first pass already helps.
            const render::IrradianceVolume* shown = entry.active ? entry.active.get() : entry.pending.get();
            if (!shown || shown->valid_count() == 0) return;
            ++stats.irradiance_volumes;
            const math::Vec3 lo = grid.bounds.min, hi = grid.bounds.max;
            const bool inside = eye.x >= lo.x && eye.y >= lo.y && eye.z >= lo.z && eye.x <= hi.x && eye.y <= hi.y && eye.z <= hi.z;
            const math::Vec3 d{std::max({lo.x - eye.x, 0.0f, eye.x - hi.x}), std::max({lo.y - eye.y, 0.0f, eye.y - hi.y}),
                               std::max({lo.z - eye.z, 0.0f, eye.z - hi.z})};
            // Inside volumes rank by size (smaller = more detailed), outside ones after them by distance.
            const float score = inside ? size.x * size.y * size.z : math::length(d);
            if (!best || (inside && !best_inside) || (inside == best_inside && score < best_score)) {
                best = shown;
                best_inside = inside;
                best_score = score;
                best_intensity = intensity;
                best_offset = offset;
            }
        });
    std::erase_if(bakes, [](const auto& kv) { return !kv.second.seen; });
    // Baked lightmap probes (ADR-0133) cover the whole baked scene: a hand-placed volume around
    // the camera is more specific and wins; otherwise the baked probes light dynamic objects.
    if (baked && (!best || !best_inside)) {
        const float offset = std::min(0.25f, 0.2f * std::min({baked->grid().spacing().x, baked->grid().spacing().y, baked->grid().spacing().z}));
        renderer.set_irradiance_volume(baked, 1.0f, offset, true);
        stats.lightmap_probes = true;
        return;
    }
    if (best) renderer.set_irradiance_volume(best, best_intensity, best_offset);
}
} // namespace


std::optional<PrimaryCamera> primary_camera(Scene& scene) {
    std::optional<PrimaryCamera> out;
    scene.world().each<CameraComponent, WorldTransform>([&](ecs::Entity e, const CameraComponent& c, const WorldTransform& wt) {
        if (out || !c.primary) return;
        math::Vec3 pos, scale;
        math::Quat rot;
        math::decompose(wt.matrix, pos, rot, scale);
        render::Camera3D camera = render::Camera3D::from_transform(pos, rot);
        camera.fov_y = math::radians(c.fov_y_degrees);
        // ADR-1553: an orthographic camera reaching the 3D path draws with a parallel projection.
        camera.ortho_height = c.projection == CameraComponent::Projection::Orthographic ? std::max(c.ortho_height, 0.01f) : 0.0f;
        camera.z_near = c.z_near;
        camera.z_far = c.z_far;
        out = PrimaryCamera{e, camera};
    });
    return out;
}

ExtractStats extract_scene(Scene& scene, GpuAssetCache& assets, render::SceneRenderer& renderer,
                           const SceneViewSettings& settings, const render::Camera3D* camera_override) {
    ExtractStats stats;
    assets.collect_procedural();
    (void)assets.pump();
    ecs::World& w = scene.world();
    render::Camera3D camera = settings.fallback_camera;
    if (camera_override) {
        camera = *camera_override;
        stats.camera_found = true;
    } else if (auto primary = primary_camera(scene)) {
        // A different primary camera is a cut (sequencer camera tracks, scripted switches) even
        // when the two cameras are close: the renderer drops its temporal history.
        renderer.set_camera_source(primary->entity.bits() + 1);
        camera = primary->camera;
        stats.camera_found = true;
    }

    render::DirectionalLight sun;
    bool has_sun = false;
    std::vector<render::PointLight> points;
    std::vector<render::SpotLight> spots;
    std::vector<render::AreaLight> areas;
    // Baked lights (LightComponent::baked) are dropped below when the scene's lightmap loads.
    std::vector<render::PointLight> baked_points;
    std::vector<render::SpotLight> baked_spots;
    std::vector<render::AreaLight> baked_areas;
    // Registers a light's cookie texture with the renderer (ADR-0195, ADR-0201); 0 = none drawn.
    const auto cookie_key = [&](const Uuid& texture) -> std::uint64_t {
        const GpuAssetCache::CookieImage* c = assets.cookie(texture);
        if (!c) {
            ++stats.missing_assets;
            return 0;
        }
        if (renderer.cookie_version(c->key) != c->version) {
            if (auto st = renderer.set_cookie(c->key, c->image, c->version); !st.ok())
                GAMUT_LOG_WARN("runtime", "light cookie {}: {}", texture.to_string(), st.error().message);
        }
        if (!renderer.has_cookie(c->key)) return 0;
        ++stats.light_cookies;
        return c->key;
    };
    w.each<LightComponent, WorldTransform>([&](const LightComponent& l, const WorldTransform& wt) {
        if (!l.enabled) return;
        ++stats.lights;
        const bool baked = l.baked && l.type != LightComponent::Type::Directional;
        if (l.type == LightComponent::Type::Directional) {
            if (has_sun) return;
            has_sun = true;
            sun.direction = math::normalize(wt.matrix.transform_vector({0, 0, -1}));
            sun.color = l.color;
            sun.intensity = l.intensity;
            sun.shadows = l.shadows;
            if (!l.cookie.is_nil()) {
                const math::Vec3 x = wt.matrix.transform_vector({1, 0, 0});
                sun.cookie_right = math::length(x) > 1e-6f ? math::normalize(x) : math::Vec3{1, 0, 0};
                sun.cookie_size = std::isfinite(l.cookie_size) && l.cookie_size > 0.0f ? l.cookie_size : 10.0f;
                sun.cookie = cookie_key(l.cookie);
            }
        } else if (l.type == LightComponent::Type::Spot) {
            render::SpotLight sl;
            sl.position = wt.matrix.transform_point({});
            sl.direction = math::normalize(wt.matrix.transform_vector({0, 0, -1}));
            sl.color = l.color;
            sl.intensity = l.intensity;
            sl.range = l.range;
            sl.cast_shadows = l.shadows;
            sl.contact_shadow_length = l.contact_shadow_length; // ADR-1501
            sl.volumetric = l.volumetric;                       // ADR-2419
            const float outer = std::isfinite(l.outer_angle_degrees) ? std::clamp(l.outer_angle_degrees, 0.1f, 89.5f) : 30.0f;
            sl.outer_angle = math::radians(outer);
            sl.inner_angle = math::radians(std::isfinite(l.inner_angle_degrees) ? std::clamp(l.inner_angle_degrees, 0.0f, outer) : outer);
            if (!l.cookie.is_nil()) {
                const math::Vec3 x = wt.matrix.transform_vector({1, 0, 0});
                sl.right = math::length(x) > 1e-6f ? math::normalize(x) : math::Vec3{1, 0, 0};
                sl.cookie = cookie_key(l.cookie);
            }
            (baked ? baked_spots : spots).push_back(sl);
        } else if (l.type == LightComponent::Type::Area) {
            render::AreaLight al;
            al.position = wt.matrix.transform_point({});
            al.direction = math::normalize(wt.matrix.transform_vector({0, 0, -1}));
            const math::Vec3 x = wt.matrix.transform_vector({1, 0, 0}), y = wt.matrix.transform_vector({0, 1, 0});
            al.right = math::length(x) > 1e-6f ? math::normalize(x) : math::Vec3{1, 0, 0};
            al.color = l.color;
            al.intensity = l.intensity;
            al.range = l.range;
            // The entity's scale stretches the rectangle like any other child of the transform.
            al.width = l.width * math::length(x);
            al.height = l.height * math::length(y);
            al.cast_shadows = l.shadows; // ADR-1367
            al.volumetric = l.volumetric; // ADR-2419
            (baked ? baked_areas : areas).push_back(al);
        } else {
            render::PointLight p;
            p.position = wt.matrix.transform_point({});
            p.color = l.color;
            p.intensity = l.intensity;
            p.range = l.range;
            p.cast_shadows = l.shadows;
            p.contact_shadow_length = l.contact_shadow_length; // ADR-1501
            p.volumetric = l.volumetric;                       // ADR-2419
            p.radius = std::isfinite(l.radius) ? std::max(l.radius, 0.0f) : 0.0f;
            if (!l.cookie.is_nil()) {
                const math::Vec3 x = wt.matrix.transform_vector({1, 0, 0}), f = wt.matrix.transform_vector({0, 0, -1});
                p.right = math::length(x) > 1e-6f ? math::normalize(x) : math::Vec3{1, 0, 0};
                p.forward = math::length(f) > 1e-6f ? math::normalize(f) : math::Vec3{0, 0, -1};
                p.cookie = cookie_key(l.cookie);
            }
            (baked ? baked_points : points).push_back(p);
        }
    });
    if (!has_sun) sun.intensity = 0.0f;
    render::Environment env = settings.environment;
    bool has_env = false;
    std::string lightmap_path; // the scene's loaded lightmap (ADR-0125); empty = none
    w.each<gameplay::EnvironmentComponent>([&](const gameplay::EnvironmentComponent& e) {
        if (has_env) return;
        has_env = true;
        // Post-process volumes around the camera override parts of the look (ADR-0418).
        apply_environment(gameplay::blend_post_volumes(scene, e, camera.position), env, sun);
        if (!e.lightmap.empty()) {
            env.lightmap = assets.lightmap(e.lightmap);
            if (env.lightmap.valid()) {
                lightmap_path = e.lightmap;
                env.lightmap_direction = assets.lightmap_direction(e.lightmap);
                env.lightmap_shadowmask_direction = assets.lightmap_shadowmask_direction(e.lightmap);
            }
        }
        if (!e.environment_map.is_nil()) {
            if (auto map = assets.environment(e.environment_map)) {
                env.environment_map = *map;
                const render::ExtractedSun removed = assets.environment_sun(e.environment_map);
                if (removed.found && !has_sun) {
                    // ADR-0236: a scene lit only by the HDR keeps its sun, now as a shadowed
                    // directional light from the photo's sun direction (undoing the sky rotation).
                    const float rot = env.environment_rotation, c = std::cos(rot), sn = std::sin(rot);
                    const math::Vec3 d = removed.direction;
                    const math::Vec3 towards{c * d.x - sn * d.z, d.y, sn * d.x + c * d.z};
                    const float peak = std::max({removed.irradiance.x, removed.irradiance.y, removed.irradiance.z});
                    if (peak > 0.0f) {
                        has_sun = true;
                        sun.direction = -math::normalize(towards);
                        sun.color = {removed.irradiance.x / peak, removed.irradiance.y / peak, removed.irradiance.z / peak, 1};
                        sun.intensity = peak * env.environment_intensity;
                        sun.shadows = true;
                    }
                }
                // The photographed sun was removed: draw the scene sun's disc instead, where the
                // directional light actually is.
                env.environment_sun_disc = has_sun && -sun.direction.y > -0.02f && removed.found;
            } else {
                ++stats.missing_assets;
            }
        } else if (e.physical_sky) {
            render::AtmosphereSettings a;
            a.sun_direction = -sun.direction;
            const float scale = std::isfinite(e.atmosphere_intensity) ? std::max(e.atmosphere_intensity, 0.0f) : 1.0f;
            a.sun_illuminance = (has_sun ? sun.intensity : 3.0f) * scale;
            a.rayleigh_scale = e.atmosphere_density;
            a.mie_scale = e.atmosphere_haze;
            a.ground_albedo = {e.ground.r, e.ground.g, e.ground.b};
            a.width = assets.environment_bake().cube_size <= 128 ? 64 : 128; // Low tier: ~4x cheaper CPU bake
            if (auto map = assets.atmosphere(a)) {
                env.environment_map = *map;
                env.environment_sun_disc = has_sun && a.sun_direction.y > -0.02f; // no sun disc drawn on the ground at night
                env.environment_rotation = 0.0f; // the sky is baked in world space
                if (e.atmosphere_tints_sun && has_sun) {
                    const math::Vec3 t = render::atmosphere_sun_transmittance(a);
                    sun.color = {sun.color.r * t.x, sun.color.g * t.y, sun.color.b * t.z, sun.color.a};
                }
            } else {
                GAMUT_LOG_ERROR("runtime", "physical sky: {}", map.error().message);
            }
        }
    });
    apply_wind_sources(scene, camera.position, env);
    if (lightmap_path.empty()) { // no lightmap holds them: light them in real time
        points.insert(points.end(), baked_points.begin(), baked_points.end());
        spots.insert(spots.end(), baked_spots.begin(), baked_spots.end());
        areas.insert(areas.end(), baked_areas.begin(), baked_areas.end());
    }
    renderer.begin(camera, sun, env);
    for (const auto& p : points) renderer.add_point_light(p);
    for (const auto& sl : spots) renderer.add_spot_light(sl);
    for (const auto& al : areas) renderer.add_area_light(al);
    if (!assets.capturing_probes()) {
        apply_reflection_probes(scene, assets, renderer, settings, stats);
        apply_irradiance_volumes(scene, assets, renderer, settings, camera.position, stats,
                                 lightmap_path.empty() ? nullptr : assets.lightmap_probes(lightmap_path));
    }
    static_assert(static_cast<int>(gameplay::DecalComponent::Blend::Additive) == static_cast<int>(render::DecalBlend::Additive));
    static_assert(static_cast<int>(gameplay::DecalComponent::Blend::Alpha) == static_cast<int>(render::DecalBlend::Alpha));
    const bool streaming = assets.residency_settings().mip_streaming; // footprints feed GpuAssetCache::stream_mips
    w.each<gameplay::DecalComponent, WorldTransform>([&](const gameplay::DecalComponent& d, const WorldTransform& wt) {
        if (!d.visible) return;
        render::Decal decal;
        const math::Vec3 size{std::max(d.size.x, 0.001f), std::max(d.size.y, 0.001f), std::max(d.size.z, 0.001f)};
        decal.transform = wt.matrix * math::Mat4::scale(size);
        if (!d.texture.is_nil()) {
            if (streaming)
                assets.note_footprint(d.texture, runtime::projected_pixels(camera, math::Aabb{{-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}}.transformed(decal.transform),
                                                                       assets.residency_settings().screen_height));
            auto tex = assets.texture(d.texture);
            if (tex) decal.texture = *tex;
            else if (tex.error().code == ErrorCode::Pending) {
                ++stats.loading_assets; // an untextured decal would flash: wait for it
                return;
            } else ++stats.missing_assets;
            decal.nearest_filter = assets.texture_nearest(d.texture);
        }
        decal.color = d.color;
        decal.blend = static_cast<render::DecalBlend>(std::min<int>(static_cast<int>(d.blend), 2));
        decal.uv = {d.uv_min.x, d.uv_min.y, d.uv_max.x, d.uv_max.y};
        decal.angle_fade = d.angle_fade;
        decal.depth_fade = d.depth_fade;
        decal.sort_order = d.sort_order;
        renderer.add_decal(decal);
        ++stats.decals;
    });

    // Fog volumes (ADR-0098): only while the environment has volumetric fog on.
    if (env.volumetric_fog.enabled)
        w.each<gameplay::FogVolumeComponent, WorldTransform>([&](const gameplay::FogVolumeComponent& f, const WorldTransform& wt) {
            if (!f.visible || !(f.density > 0.0f)) return;
            render::FogVolume fv;
            const math::Vec3 size{std::max(f.size.x, 0.001f), std::max(f.size.y, 0.001f), std::max(f.size.z, 0.001f)};
            fv.transform = wt.matrix * math::Mat4::scale(size);
            fv.density = f.density;
            fv.albedo = f.albedo;
            fv.edge_fade = f.edge_fade;
            renderer.add_fog_volume(fv);
            ++stats.fog_volumes;
        });

    // Mirrors (ADR-0282): the entity's local XY rectangle, reflecting along local +Z.
    w.each<gameplay::MirrorComponent, WorldTransform>([&](const gameplay::MirrorComponent& m, const WorldTransform& wt) {
        if (!m.visible) return;
        render::MirrorSurface ms;
        ms.center = wt.matrix.transform_point({0, 0, 0});
        const math::Vec3 x = wt.matrix.transform_vector({1, 0, 0}), y = wt.matrix.transform_vector({0, 1, 0});
        const math::Vec3 z = wt.matrix.transform_vector({0, 0, 1});
        if (!(math::length(x) > 1e-6f) || !(math::length(y) > 1e-6f) || !(math::length(z) > 1e-6f)) return;
        ms.normal = math::normalize(z);
        ms.up = math::normalize(y);
        ms.half_extent = {0.5f * m.size.x * math::length(x), 0.5f * m.size.y * math::length(y)};
        ms.tint = m.tint;
        ms.reflectance = m.reflectance;
        ms.fog = m.haze;
        ms.fallback = m.fallback_color;
        ms.planar_reflection = m.planar_reflection;
        renderer.add_mirror(ms);
        ++stats.mirrors;
    });

    // Water volumes (ADR-0095): the gameplay wave set at the simulated water time, so buoyancy
    // matches; outside play (water time 0) the editor preview animates on wall-clock time.
    {
        const double sim_time = gameplay::water_time(scene);
        double wt = sim_time;
        if (wt <= 0.0)
            wt = std::fmod(std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(), 86400.0);
        const auto wave_time = static_cast<float>(std::fmod(wt, 3600.0));
        bool any = false;
        w.each<gameplay::WaterComponent>([&](Entity, const gameplay::WaterComponent& c) { any = any || c.visible; });
        if (any) {
            for (const gameplay::WaterVolume& v : gameplay::water_volumes(scene)) {
                if (!v.water->visible) continue;
                render::WaterSurface ws;
                ws.center = v.center;
                ws.half_extent = v.half_extent;
                ws.yaw = v.yaw;
                const gameplay::WaterWaves waves = sim_time > 0.0 ? v.waves : gameplay::water_waves(*v.water, wt);
                static_assert(gameplay::kWaterWaves == std::tuple_size_v<decltype(ws.waves)>);
                for (std::size_t i = 0; i < waves.size(); ++i)
                    ws.waves[i] = {waves[i].direction, waves[i].k, waves[i].amplitude, waves[i].q, waves[i].phase};
                ws.shallow_color = v.water->shallow_color;
                ws.deep_color = v.water->deep_color;
                ws.clarity = v.water->clarity;
                ws.foam = v.water->foam;
                ws.refraction = v.water->refraction;
                ws.roughness = v.water->roughness;
                ws.resolution = static_cast<std::uint32_t>(std::clamp(v.water->resolution, 16, 512));
                ws.time = wave_time;
                // ADR-0261: spectrum water passes its ocean tile (at the preview time outside play).
                if (v.water->waves == gameplay::WaveModel::Spectrum)
                    ws.ocean = sim_time > 0.0 ? v.ocean : gameplay::water_ocean(scene, v.entity, *v.water, wt);
                renderer.add_water(ws);
                ++stats.water_surfaces;
            }
        }
    }

    std::vector<math::Mat4> palette;
    std::vector<float> corrective_weights; // morph weights with corrective shapes added (ADR-0220)
    // Pose-corrective network evaluations of this frame (ADR-1378), one per skeleton and network.
    struct PoseNetworkFrame {
        Entity root;
        const GpuModel* model{nullptr};
        std::int32_t network{-1};
        std::uint64_t signature{0};
        std::vector<math::Vec3> offsets;
    };
    std::deque<PoseNetworkFrame> pose_frames; // stable addresses while it grows
    std::vector<math::Mat4> pose_skin;
    // Render layers (ADR-0282).
    const auto apply_layer = [](const scene::MeshRendererComponent& mr, render::Material& m) {
        m.reflection_only = mr.layer == scene::RenderLayer::ReflectionOnly;
        m.main_only = mr.layer == scene::RenderLayer::MainOnly;
        // ADR-0392: a shadow without a body. It always casts (that is all it does).
        m.shadow_only = mr.layer == scene::RenderLayer::ShadowOnly;
        if (m.shadow_only) m.cast_shadows = true;
        m.peripheral_inner_deg = mr.peripheral_inner; // ADR-0284
        m.peripheral_outer_deg = mr.peripheral_outer;
    };
    const auto apply_overrides = [&](Entity entity, render::Material& m) {
        const auto* o = w.get<gameplay::MaterialOverridesComponent>(entity);
        if (!o) return;
        m.uv_offset = {m.uv_offset.x + o->uv_offset.x + o->scrolled.x, m.uv_offset.y + o->uv_offset.y + o->scrolled.y};
        if (o->override_emissive) {
            m.emissive = o->emissive;
            m.emissive_strength = o->emissive_strength;
        }
    };
    w.each<terrain::TerrainComponent, terrain::TerrainRuntime, WorldTransform>(
        [&](Entity entity, const terrain::TerrainComponent& t, const terrain::TerrainRuntime& rt, const WorldTransform& wt) {
            if (!t.visible || !rt.data || rt.chunks.empty()) return;
            render::Material m;
            m.base_color = {1, 1, 1, 1};
            m.metallic = 0.0f;
            m.roughness = std::clamp(t.roughness, 0.0f, 1.0f);
            m.cast_shadows = t.cast_shadows;
            if (auto sh = assets.terrain_shader(); sh) m.surface_shader = *sh;
            const auto resolve = [&](const Uuid& tex, rhi::TextureHandle& out) {
                if (tex.is_nil()) return false;
                if (auto h = assets.texture(tex); h) {
                    out = *h;
                    return true;
                } else if (h.error().code == ErrorCode::Pending) {
                    ++stats.loading_assets;
                } else {
                    ++stats.missing_assets;
                }
                return false;
            };
            if (m.surface_shader && assets.terrain_texture_arrays()) {
                // Terrain material v2 (ADR-1286): 16 layers through texture arrays.
                std::array<bool, terrain::kMaxLayers> textured{}, normal_mapped{};
                std::array<rhi::TextureHandle, terrain::kMaxLayers> albedo{}, normals{};
                for (std::uint32_t i = 0; i < terrain::kMaxLayers; ++i) {
                    textured[i] = resolve(t.layer_texture(i), albedo[i]);
                    if (textured[i]) normal_mapped[i] = resolve(t.layer_normal(i), normals[i]);
                }
                const auto table = terrain::terrain_layer_table(t, textured, normal_mapped);
                const std::uint32_t size = std::clamp(t.layer_texture_size, 256u, 2048u);
                const auto tex = assets.terrain_textures(entity.bits(), rt.data, albedo, normals, size, table);
                m.shader_texture_count = 4;
                m.shader_texture_arrays = 0b0111;
                m.shader_textures[0] = tex.weights;
                m.shader_textures[1] = tex.albedo;
                m.shader_textures[2] = tex.normals;
                m.shader_textures[3] = tex.table;
            } else {
                rhi::TextureHandle* slots[terrain::kLayerCount] = {&m.base_color_texture, &m.metallic_roughness_texture,
                                                                  &m.normal_texture, &m.emissive_texture};
                std::array<bool, terrain::kLayerCount> textured{}, normal_mapped{};
                for (std::uint32_t i = 0; i < terrain::kLayerCount; ++i) textured[i] = resolve(t.layer_texture(i), *slots[i]);
                const terrain::TerrainShading shading = terrain::terrain_shading(t, textured, normal_mapped);
                for (std::uint32_t i = 0; i < terrain::kLayerCount; ++i) m.shader_params[i] = shading.params[i];
                // The terrain never uses metallic: its slot carries the layer bits (terrain_surface_code).
                m.metallic = static_cast<float>(shading.bits);
            }
            m.triplanar_sharpness = std::isfinite(t.projection_sharpness) ? std::clamp(t.projection_sharpness, 1.0f, 64.0f) : 4.0f;
            m.normal_scale = std::isfinite(t.normal_strength) ? std::clamp(t.normal_strength, 0.0f, 4.0f) : 1.0f;
            // Scale is ignored (the component's size sets the extent): normalized axes.
            const math::Mat4 model = terrain::rigid_matrix(wt.matrix);
            const std::uint64_t motion_base = (entity.bits() + 1) * 0x9E3779B97F4A7C15ull; // distinct per chunk
            for (std::size_t i = 0; i < rt.chunks.size(); ++i) {
                if (!rt.chunks[i]) continue;
                const render::GpuMesh* mesh = assets.procedural(*rt.chunks[i]);
                if (!mesh) continue;
                renderer.submit(*mesh, m, model, (motion_base + i) | 1u);
                ++stats.terrain_chunks;
            }
        });
    assets.retire_terrain_textures();
    // Foliage entities draw their MeshRenderer once per scattered instance. The copies live in a
    // retained instance group per entity and mesh (ADR-0164), rebuilt only when the scatter, the
    // terrain transform, the mesh or the material change; each frame the renderer keeps the
    // clusters within the draw distance and drops shadows beyond the tier's shadow fraction
    // (ADR-0150), per cluster rather than per instance.
    // Small clusters keep the draw-distance edge close to the per-instance one (ADR-0164).
    constexpr std::uint32_t kFoliageCluster = 32;
    constexpr std::uint32_t kFoliageTiles = 8; // retained groups per layer side
    const float foliage_scale = renderer.settings().foliage_distance_scale;
    const float foliage_shadow = renderer.settings().foliage_shadow_fraction;
    struct FoliageView {
        const terrain::FoliageRuntime* runtime{nullptr};
        math::Mat4 model{math::Mat4::identity()};
        std::uint64_t revision{0};
        render::SceneRenderer::InstanceGroupDraw limits;
        const terrain::FoliageComponent* comp{nullptr};
        bool counted{false};
    };
    FoliageView fv;
    const auto foliage_view = [&](const terrain::FoliageRuntime* fr, const terrain::FoliageComponent* fc) -> bool {
        if (!fr || !fc) return false;
        fv = FoliageView{};
        const auto* twt = fr->terrain.is_null() ? nullptr : w.get<WorldTransform>(fr->terrain);
        if (!twt || fr->instances == 0) return true;
        fv.runtime = fr;
        fv.comp = fc;
        fv.model = terrain::rigid_matrix(twt->matrix);
        const float range = (std::isfinite(fc->draw_distance) ? std::max(fc->draw_distance, 0.0f) : 0.0f) * foliage_scale;
        fv.limits.max_distance = range;
        fv.limits.shadow_distance = range * foliage_shadow;
        // Dissolve band (ADR-0407), scaled with the tier's range like the distance itself.
        fv.limits.fade_distance = (std::isfinite(fc->fade_distance) ? std::max(fc->fade_distance, 0.0f) : 0.0f) * foliage_scale;
        std::uint64_t h = 1469598103934665603ull;
        const auto hash = [&h](const void* data, std::size_t n) {
            const auto* b = static_cast<const std::uint8_t*>(data);
            for (std::size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
        };
        // Per-tile revisions (below) add the chunk revisions, so a brush dab rebuilds only the
        // tiles it touched.
        hash(&fr->settings, sizeof(fr->settings));
        hash(&fv.model, sizeof(fv.model));
        const std::size_t nchunks = fr->chunks.size();
        hash(&nchunks, sizeof(nchunks));
        fv.revision = h;
        return true;
    };
    // Optional components of the current archetype, resolved once per archetype rather than
    // looked up per entity (most renderers have none of them).
    struct OptionalColumns {
        const terrain::FoliageRuntime* foliage_runtime{nullptr};
        const terrain::FoliageComponent* foliage{nullptr};
        const scene::ProceduralMeshComponent* procedural{nullptr};
        const gameplay::MaterialOverridesComponent* overrides{nullptr};
        const animation::SkinnedMeshComponent* skinned{nullptr};
    };
    OptionalColumns oc;
    std::string_view last_primitive;
    const render::GpuMesh* last_primitive_mesh = nullptr;
    const auto row_of = [](const auto* column, std::size_t row) { return column ? column + row : nullptr; };
    const auto apply_row_overrides = [](const gameplay::MaterialOverridesComponent* o, render::Material& m) {
        if (!o) return;
        m.uv_offset = {m.uv_offset.x + o->uv_offset.x + o->scrolled.x, m.uv_offset.y + o->uv_offset.y + o->scrolled.y};
        if (o->override_emissive) {
            m.emissive = o->emissive;
            m.emissive_strength = o->emissive_strength;
        }
    };
    // Renderers without a material asset reuse one Material and rewrite only the fields they
    // set (and the fields MaterialOverrides may have changed): value-initialising a fresh
    // 312-byte Material per renderer was the largest single cost of extraction.
    const render::Material default_material{};
    render::Material plain_material = default_material;
    const auto plain = [&](const MeshRendererComponent& mr) -> render::Material& {
        render::Material& m = plain_material;
        m.base_color = mr.base_color;
        m.metallic = mr.metallic;
        m.roughness = mr.roughness;
        m.cast_shadows = mr.cast_shadows;
        apply_layer(mr, m);
        m.uv_offset = default_material.uv_offset;
        m.emissive = default_material.emissive;
        m.emissive_strength = default_material.emissive_strength;
        return m;
    };
    const auto draw_renderer = [&](Entity entity, std::size_t row, const MeshRendererComponent& mr, const WorldTransform& wt) {
        if (!mr.visible) return;
        const std::uint64_t motion_id = entity.bits() + 1; // stable per entity; never 0 for live entities
        const bool scattered = foliage_view(row_of(oc.foliage_runtime, row), row_of(oc.foliage, row));
        const gameplay::MaterialOverridesComponent* overrides = row_of(oc.overrides, row);
        // `retain`: the mesh is the asset's own (not a per-entity morphed copy), so an unchanged
        // renderer may be drawn from a retained static group (ADR-0230).
        const auto emit = [&](const render::GpuMesh& base, const render::Material& m, bool retain = true) {
            // Baked lighting (ADR-0125): static renderers draw their lightmapped copy when the
            // scene's lightmap has a current bake for them.
            const GpuAssetCache::LightmappedMesh lmm = mr.lightmapped && !scattered && !lightmap_path.empty()
                                                           ? assets.lightmapped_mesh(lightmap_path, scene, entity)
                                                           : GpuAssetCache::LightmappedMesh{};
            const render::GpuMesh* lm = lmm.mesh;
            const render::GpuMesh& mesh = lm ? *lm : base;
            if (lm) ++stats.lightmapped;
            if (streaming && !mr.material_asset.is_nil())
                assets.note_material_footprint(mr.material_asset,
                                               runtime::projected_pixels(camera, mesh.bounds.transformed(wt.matrix), assets.residency_settings().screen_height));
            if (!scattered) {
                if (retain) renderer.submit_static(motion_id, mesh, m, wt.matrix, lmm.uv_offset);
                else renderer.submit(mesh, m, wt.matrix, motion_id, lmm.uv_offset);
                return;
            }
            if (!fv.runtime) return;
            const terrain::FoliageRuntime& fr = *fv.runtime;
            const std::uint64_t key = (entity.bits() * 0x9E3779B97F4A7C15ull) ^ reinterpret_cast<std::uintptr_t>(&mesh);
            // A mesh replaced at the same address (hot reload) must not reuse stale cluster bounds.
            std::uint64_t revision = fv.revision;
            for (const float f : {mesh.bounds.min.x, mesh.bounds.min.y, mesh.bounds.min.z, mesh.bounds.max.x, mesh.bounds.max.y,
                                  mesh.bounds.max.z}) {
                std::uint32_t bits = 0;
                std::memcpy(&bits, &f, sizeof(bits));
                revision = (revision ^ bits) * 1099511628211ull;
            }
            // One retained group per tile of terrain chunks (at most kFoliageTiles x kFoliageTiles
            // per layer): painting re-uploads and re-sorts only the tiles whose chunks changed,
            // instead of every instance of the layer.
            const auto cps = static_cast<std::uint32_t>(std::lround(std::sqrt(static_cast<double>(fr.chunks.size()))));
            const bool square = static_cast<std::size_t>(cps) * cps == fr.chunks.size() && cps > 0;
            const std::uint32_t tile = square ? (cps + kFoliageTiles - 1) / kFoliageTiles : 1;
            const std::uint32_t tiles = square ? (cps + tile - 1) / tile : 1;
            // Octahedral impostors (ADR-0956): beyond impostor_distance the same instances draw
            // as baked cards; the mesh dissolves over the last tenth while the cards fill in the
            // complementary pixels.
            render::SceneRenderer::InstanceGroupDraw near_limits = fv.limits;
            render::SceneRenderer::InstanceGroupDraw far_limits = fv.limits;
            const GpuAssetCache::Impostor* imp = nullptr;
            const float impostor_d = fv.comp && std::isfinite(fv.comp->impostor_distance)
                                         ? std::max(fv.comp->impostor_distance, 0.0f) * foliage_scale
                                         : 0.0f;
            if (impostor_d > 0.0f && impostor_d < fv.limits.max_distance) {
                imp = assets.impostor(mr, [&]() -> const scene::ProceduralMesh* {
                    const auto* pmc = row_of(oc.procedural, row);
                    return pmc && pmc->mesh ? pmc->mesh.get() : nullptr;
                }());
                if (imp) {
                    const float band = impostor_d * 0.1f;
                    near_limits.max_distance = impostor_d;
                    near_limits.fade_distance = band;
                    far_limits.min_distance = impostor_d - band;
                    far_limits.min_fade_distance = band;
                    near_limits.distance_from_origins = far_limits.distance_from_origins = true;
                }
            }
            std::uint32_t drawn = 0;
            for (std::uint32_t tz = 0; tz < tiles; ++tz) {
                for (std::uint32_t tx = 0; tx < tiles; ++tx) {
                    std::uint64_t tile_rev = revision;
                    std::uint32_t count = 0;
                    const auto for_chunks = [&](auto&& fn) {
                        if (!square) {
                            for (std::size_t c = 0; c < fr.chunks.size(); ++c) fn(c);
                            return;
                        }
                        for (std::uint32_t cz = tz * tile; cz < std::min(cps, (tz + 1) * tile); ++cz)
                            for (std::uint32_t cx = tx * tile; cx < std::min(cps, (tx + 1) * tile); ++cx)
                                fn(static_cast<std::size_t>(cz) * cps + cx);
                    };
                    for_chunks([&](std::size_t c) {
                        const std::uint64_t built = c < fr.chunk_built.size() ? fr.chunk_built[c] : 0;
                        tile_rev = (tile_rev ^ built) * 1099511628211ull;
                        tile_rev = (tile_rev ^ fr.chunks[c].size()) * 1099511628211ull;
                        count += static_cast<std::uint32_t>(fr.chunks[c].size());
                    });
                    if (count == 0) continue;
                    const auto build_instances = [&](std::vector<math::Mat4>& out) {
                        out.reserve(count);
                        for_chunks([&](std::size_t c) {
                            for (const math::Mat4& local : fr.chunks[c]) out.push_back(fv.model * local);
                        });
                    };
                    const std::uint64_t tile_key = key ^ ((static_cast<std::uint64_t>(tz) * tiles + tx + 1) * 0xC2B2AE3D27D4EB4Full);
                    if (imp) {
                        const std::uint32_t far_group = renderer.cached_instance_group(
                            tile_key ^ 0x1D905706A3B1C4E5ull, tile_rev, imp->quad, imp->material, build_instances, kFoliageCluster);
                        const std::uint32_t far = renderer.submit_instance_group(far_group, far_limits);
                        drawn += far;
                        if (!fv.counted) stats.foliage_impostors += far;
                    }
                    const std::uint32_t group =
                        renderer.cached_instance_group(tile_key, tile_rev, mesh, m, build_instances, kFoliageCluster);
                    drawn += renderer.submit_instance_group(group, near_limits); // static: no motion id
                }
            }
            if (!fv.counted) {
                stats.foliage_instances += drawn;
                fv.counted = true;
            }
        };
        const auto* pm = row_of(oc.procedural, row);
        if (pm && pm->mesh) {
            const render::GpuMesh* mesh = assets.procedural(*pm->mesh);
            if (!mesh) return; // empty geometry draws nothing
            render::Material m;
            m.base_color = mr.base_color;
            m.metallic = mr.metallic;
            m.roughness = mr.roughness;
            if (!mr.material_asset.is_nil()) {
                if (auto mat = assets.material(mr.material_asset); mat) {
                    m = *mat;
                    m.base_color = {m.base_color.r * mr.base_color.r, m.base_color.g * mr.base_color.g,
                                    m.base_color.b * mr.base_color.b, m.base_color.a * mr.base_color.a};
                } else {
                    ++stats.missing_assets;
                }
            }
            m.cast_shadows = mr.cast_shadows;
        apply_layer(mr, m);
            apply_row_overrides(overrides, m);
            emit(*mesh, m);
            ++stats.meshes;
            return;
        }
        if (!mr.mesh_asset.is_nil()) {
            auto model = assets.model(mr.mesh_asset);
            if (!model && model.error().code == ErrorCode::Pending) {
                if (streaming && mr.material_asset.is_nil()) assets.note_reloading_model(mr.mesh_asset, mr.mesh_index, wt.matrix, camera);
                ++stats.loading_assets; // drawn once resident
                return;
            }
            if (!model || mr.mesh_index >= (*model)->meshes.size()) {
                ++stats.missing_assets;
                return;
            }
            render::Material m = (*model)->mesh_materials[mr.mesh_index];
            if (!mr.material_asset.is_nil()) {
                if (auto mat = assets.material(mr.material_asset); mat) m = *mat;
                else ++stats.missing_assets;
            } else if (mr.mesh_index < (*model)->eyes.size() && (*model)->eyes[mr.mesh_index]) {
                m.shader_params = eye_shader_params(*(*model)->eyes[mr.mesh_index], axis_scale(wt.matrix));
            }
            m.base_color = {m.base_color.r * mr.base_color.r, m.base_color.g * mr.base_color.g,
                            m.base_color.b * mr.base_color.b, m.base_color.a * mr.base_color.a};
            m.cast_shadows = mr.cast_shadows;
        apply_layer(mr, m);
            apply_row_overrides(overrides, m);
            const GpuModel& gm = **model;
            // Morph targets: the entity's own weights, else its node's (the Animator writes the
            // node entity; multi-primitive nodes draw from child entities), else the mesh defaults.
            const render::GpuMesh* drawn = &gm.meshes[mr.mesh_index];
            if (mr.mesh_index < gm.cpu.meshes.size() &&
                (!gm.cpu.meshes[mr.mesh_index].data.morphs.empty() || gm.cpu.meshes[mr.mesh_index].pose_network >= 0)) {
                const auto* h = w.get<scene::Hierarchy>(entity);
                const Entity parent = h ? h->parent : Entity{};
                const auto* mw = w.get<animation::MorphWeightsComponent>(entity);
                if (!mw && parent != Entity{}) mw = w.get<animation::MorphWeightsComponent>(parent);
                std::span<const float> weights = gm.cpu.meshes[mr.mesh_index].data.morph_weights;
                if (mw) {
                    weights = mw->weights;
                } else if (!gm.node_morph_weights.empty()) {
                    // Static glTF node.weights: the node entity is the mesh entity or its parent.
                    const auto* own = w.get<scene::Name>(entity);
                    const auto* up = parent != Entity{} ? w.get<scene::Name>(parent) : nullptr;
                    for (const auto& [node, nw] : gm.node_morph_weights)
                        if ((own && own->value == node) || (up && up->value == node)) {
                            weights = nw;
                            break;
                        }
                }
                // Corrective shapes (ADR-0220): weights driven by the posed joints' local rotations,
                // so clips, IK and edited poses all reach them; evaluated before skinning.
                if (const auto* sk = row_of(oc.skinned, row);
                    sk && sk->skin < gm.cpu.skins.size() && !gm.cpu.skins[sk->skin].correctives.empty()) {
                    const Entity root = scene.find(sk->skeleton);
                    if (root != Entity{}) {
                        const auto& nodes = skeleton_nodes(scene, root, mr.mesh_asset, gm);
                        const auto local = [&](std::uint32_t node) {
                            const Entity je = node < nodes.size() ? nodes[node] : Entity{};
                            const auto* t = je != Entity{} ? w.get<scene::Transform>(je) : nullptr;
                            return t ? t->rotation : gm.cpu.nodes[node].rotation;
                        };
                        if (assets::corrective_mesh_weights(gm.cpu, gm.cpu.skins[sk->skin], gm.cpu.meshes[mr.mesh_index].data, weights, local,
                                                            corrective_weights) > 0)
                            ++stats.correctives;
                        weights = corrective_weights;
                    }
                }
                // Expression wrinkle maps (ADR-1381): region weights from the final morph weights.
                if (mr.material_asset.is_nil() && mr.mesh_index < gm.wrinkles.size() && gm.wrinkles[mr.mesh_index])
                    m.shader_params = wrinkle_shader_params(*gm.wrinkles[mr.mesh_index], weights);
                // Pose-corrective network (ADR-1378): evaluated once per skeleton and network per
                // frame from the posed skin matrices, shared by every primitive it drives.
                std::span<const math::Vec3> pose_offsets;
                std::uint64_t pose_signature = 0;
                if (const std::int32_t pn = gm.cpu.meshes[mr.mesh_index].pose_network; pn >= 0 && !scattered) {
                    const assets::ModelPoseNetwork& net = gm.cpu.pose_networks[std::size_t(pn)];
                    const auto* sk = row_of(oc.skinned, row);
                    const Entity root = sk && sk->skin == net.skin ? scene.find(sk->skeleton) : Entity{};
                    if (root != Entity{}) {
                        PoseNetworkFrame* hit = nullptr;
                        for (PoseNetworkFrame& f : pose_frames)
                            if (f.root == root && f.model == &gm && f.network == pn) hit = &f;
                        if (!hit) {
                            const assets::ModelSkin& skin = gm.cpu.skins[net.skin];
                            const auto& nodes = skeleton_nodes(scene, root, mr.mesh_asset, gm);
                            pose_skin.assign(skin.joints.size(), math::Mat4{});
                            for (std::size_t j = 0; j < skin.joints.size(); ++j) {
                                const std::uint32_t node = skin.joints[j];
                                const Entity je = node < nodes.size() ? nodes[node] : Entity{};
                                if (const auto* jw = je != Entity{} ? w.get<WorldTransform>(je) : nullptr)
                                    pose_skin[j] = jw->matrix * skin.inverse_bind[j];
                            }
                            PoseNetworkFrame f{.root = root, .model = &gm, .network = pn, .signature = 0, .offsets = {}};
                            f.signature = assets::pose_network_offsets(net, pose_skin, f.offsets);
                            pose_frames.push_back(std::move(f));
                            hit = &pose_frames.back();
                            ++stats.pose_networks;
                        }
                        pose_offsets = hit->offsets;
                        pose_signature = hit->signature;
                    }
                }
                if (const render::GpuMesh* mm =
                        assets.morphed(entity.bits(), mr.mesh_asset, gm, mr.mesh_index, weights, pose_offsets, pose_signature)) {
                    drawn = mm;
                    ++stats.morphed;
                }
            }
            const auto* skinned = row_of(oc.skinned, row);
            if (!scattered && skinned && gm.max_joint[mr.mesh_index] >= 0 && skinned->skin < gm.cpu.skins.size()) {
                const assets::ModelSkin& skin = gm.cpu.skins[skinned->skin];
                const Entity root = scene.find(skinned->skeleton);
                if (root != Entity{} && static_cast<std::size_t>(gm.max_joint[mr.mesh_index]) < skin.joints.size()) {
                    const auto& nodes = skeleton_nodes(scene, root, mr.mesh_asset, gm);
                    const math::Mat4 inv_model = math::inverse(wt.matrix);
                    const auto& jb = gm.joint_bounds[mr.mesh_index];
                    palette.resize(skin.joints.size());
                    math::Aabb bounds;
                    // BodyShape (ADR-0352): per-joint girth scales in the bind frame, not inherited.
                    const auto* body = w.get<animation::BodySkinComponent>(root);
                    for (std::size_t j = 0; j < skin.joints.size(); ++j) {
                        const std::uint32_t node = skin.joints[j];
                        const Entity je = node < nodes.size() ? nodes[node] : Entity{};
                        const auto* jw = je != Entity{} ? w.get<WorldTransform>(je) : nullptr;
                        // Unbound joints keep the bind pose relative to the mesh (identity skin matrix).
                        math::Mat4 world_skin = jw ? jw->matrix * skin.inverse_bind[j] : wt.matrix;
                        if (jw && body && node < body->skin.size() && node < body->joints.size() && body->joints[node] == je)
                            world_skin = jw->matrix * body->skin[node] * skin.inverse_bind[j];
                        palette[j] = jw ? inv_model * world_skin : math::Mat4{};
                        if (j < jb.size() && jb[j].valid()) {
                            const math::Aabb b = jb[j].transformed(world_skin);
                            bounds.expand(b.min);
                            bounds.expand(b.max);
                        }
                    }
                    if (skinned->method == animation::SkinningMode::DualQuaternion) render::encode_dq_palette(palette);
                    if (streaming) {
                        const float px = runtime::projected_pixels(camera, bounds, assets.residency_settings().screen_height);
                        if (!mr.material_asset.is_nil()) assets.note_material_footprint(mr.material_asset, px);
                        else assets.note_model_footprint(mr.mesh_asset, mr.mesh_index, px);
                    }
                    renderer.submit_skinned(*drawn, m, wt.matrix, palette, bounds, motion_id);
                    ++stats.meshes;
                    ++stats.skinned;
                    return;
                }
            }
            if (streaming && mr.material_asset.is_nil())
                assets.note_model_footprint(mr.mesh_asset, mr.mesh_index,
                                            runtime::projected_pixels(camera, drawn->bounds.transformed(wt.matrix),
                                                                      assets.residency_settings().screen_height));
            emit(*drawn, m, drawn == &gm.meshes[mr.mesh_index]);
            ++stats.meshes;
            return;
        }
        // Consecutive renderers usually share a primitive: reuse the last lookup (cache entries
        // keep their address for the whole extraction).
        if (mr.primitive != last_primitive) {
            last_primitive = mr.primitive;
            last_primitive_mesh = mr.primitive.empty() ? nullptr : assets.primitive(mr.primitive);
        }
        const render::GpuMesh* mesh = last_primitive_mesh;
        if (!mesh) {
            ++stats.missing_assets;
            return;
        }
        if (mr.material_asset.is_nil()) {
            render::Material& pm_material = plain(mr);
            apply_row_overrides(overrides, pm_material);
            emit(*mesh, pm_material);
            ++stats.meshes;
            return;
        }
        render::Material m;
        m.base_color = mr.base_color;
        m.metallic = mr.metallic;
        m.roughness = mr.roughness;
        if (!mr.material_asset.is_nil()) {
            if (auto mat = assets.material(mr.material_asset); mat) {
                m = *mat;
                m.base_color = {m.base_color.r * mr.base_color.r, m.base_color.g * mr.base_color.g,
                                m.base_color.b * mr.base_color.b, m.base_color.a * mr.base_color.a};
            } else {
                ++stats.missing_assets;
            }
        }
        m.cast_shadows = mr.cast_shadows;
        apply_layer(mr, m);
        apply_row_overrides(overrides, m);
        emit(*mesh, m);
        ++stats.meshes;
    };
    w.each_archetype<MeshRendererComponent, WorldTransform>([&](ecs::Archetype& a) {
        oc.foliage_runtime = a.column_data<terrain::FoliageRuntime>();
        oc.foliage = a.column_data<terrain::FoliageComponent>();
        oc.procedural = a.column_data<scene::ProceduralMeshComponent>();
        oc.overrides = a.column_data<gameplay::MaterialOverridesComponent>();
        oc.skinned = a.column_data<animation::SkinnedMeshComponent>();
        const MeshRendererComponent* renderers = a.column_data<MeshRendererComponent>();
        const WorldTransform* transforms = a.column_data<WorldTransform>();
        const Entity* entities = a.entities().data();
        for (std::size_t r = 0, n = a.size(); r < n; ++r) draw_renderer(entities[r], r, renderers[r], transforms[r]);
    });

    // Crowd agents (ADR-0200): whole skinned models drawn from clips baked once per (model, skin,
    // clip); no joint entities and no per-agent palette upload, so agents of one clip batch.
    w.each<animation::CrowdAgentComponent, WorldTransform>([&](Entity entity, const animation::CrowdAgentComponent& ca,
                                                               const WorldTransform& wt) {
        if (ca.model.is_nil()) return;
        auto model = assets.model(ca.model);
        if (!model) {
            if (model.error().code == ErrorCode::Pending) ++stats.loading_assets;
            else ++stats.missing_assets;
            return;
        }
        const GpuModel& gm = **model;
        const GpuAssetCache::CrowdClip* cc = assets.crowd_clip(ca.model, gm, ca.skin, ca.clip);
        if (!cc) {
            ++stats.missing_assets;
            return;
        }
        const animation::CrowdBake& bake = cc->bake;
        const bool clip = !bake.clips.empty();
        const std::uint32_t frame = clip ? bake.frame_at(0, ca.time, ca.loop) : 0;
        const math::Aabb bounds = (clip && bake.clips[0].bounds.valid() ? bake.clips[0].bounds : bake.rest_bounds).transformed(wt.matrix);
        const float px = streaming ? runtime::projected_pixels(camera, bounds, assets.residency_settings().screen_height) : 0.0f;
        for (std::size_t k = 0; k < cc->meshes.size(); ++k) {
            const std::uint32_t mi = cc->meshes[k];
            render::Material m = gm.mesh_materials[mi];
            if (mi < gm.eyes.size() && gm.eyes[mi]) m.shader_params = eye_shader_params(*gm.eyes[mi], axis_scale(wt.matrix));
            m.base_color = {m.base_color.r * ca.tint.r, m.base_color.g * ca.tint.g, m.base_color.b * ca.tint.b, m.base_color.a * ca.tint.a};
            m.cast_shadows = ca.cast_shadows;
            apply_overrides(entity, m);
            if (streaming) assets.note_model_footprint(ca.model, mi, px);
            // Stable and non-zero per (agent, primitive).
            const std::uint64_t motion_id = ((entity.bits() + 1) * 0x9E3779B97F4A7C15ull) ^ (k + 1);
            renderer.submit_skinned(gm.meshes[mi], m, wt.matrix, cc->buffer, frame * bake.joints, bake.joints, bounds,
                                    motion_id ? motion_id : 1);
            ++stats.meshes;
            ++stats.skinned;
        }
        ++stats.crowd_agents;
    });

    // Sprites in 3D views (ADR-0265): double-sided cards on the plane primitive, lit, shadowed
    // and depth-tested with the rest of the scene. This is what hybrid 2D/3D scenes are made of.
    if (w.count<SpriteComponent>() > 0) {
        const render::GpuMesh* card = assets.primitive("plane");
        const math::Mat4 camera_basis = math::inverse(camera.view);
        // The plane lies in XZ facing +Y; this turns it into XY facing +Z with v = 0 at the top.
        const math::Mat4 stand_up = math::Mat4::rotation(math::Quat::axis_angle({1, 0, 0}, math::radians(90.0f)));
        w.each<SpriteComponent, WorldTransform>([&](Entity entity, const SpriteComponent& sp, const WorldTransform& wt) {
            if (!sp.visible) return;
            if (!card) {
                ++stats.missing_assets;
                return;
            }
            render::Material m;
            if (!sp.texture_asset.is_nil()) {
                auto tex = assets.texture(sp.texture_asset);
                if (!tex) {
                    if (tex.error().code == ErrorCode::Pending) ++stats.loading_assets;
                    else ++stats.missing_assets;
                    return; // a white card would flash
                }
                m.base_color_texture = *tex;
                m.nearest_filter = assets.texture_nearest(sp.texture_asset);
            }
            if (!sp.normal_map_asset.is_nil() && !sp.unlit)
                if (auto nmap = assets.texture(sp.normal_map_asset)) m.normal_texture = *nmap;
            m.base_color = sp.tint;
            m.metallic = 0.0f;
            m.roughness = 0.9f;
            m.unlit = sp.unlit;
            m.double_sided = true;
            m.cast_shadows = sp.cast_shadows;
            if (sp.alpha_cutoff > 0.0f) m.alpha_cutoff = sp.alpha_cutoff;
            else if (sp.tint.a < 1.0f || !sp.texture_asset.is_nil()) m.blend = render::MaterialBlend::Alpha;
            // Texture region u0, v0 (top) .. u1, v1 (bottom); a flip mirrors it. A rotated region
            // (ADR-1523) holds the image a quarter turn clockwise: the card is turned a quarter turn
            // back, so the image's x runs along the region's v and a horizontal flip mirrors v.
            const bool mirror_u = sp.uv_rotated ? sp.flip_y : sp.flip_x, mirror_v = sp.uv_rotated ? sp.flip_x : sp.flip_y;
            const float u0 = mirror_u ? sp.uv.z : sp.uv.x, u1 = mirror_u ? sp.uv.x : sp.uv.z;
            const float v0 = mirror_v ? sp.uv.w : sp.uv.y, v1 = mirror_v ? sp.uv.y : sp.uv.w;
            m.uv_scale = {u1 - u0, v1 - v0};
            m.uv_offset = {u0, v0};
            const math::Mat4 pivot_shift = math::Mat4::translation({(0.5f - sp.pivot.x) * sp.size.x, (0.5f - sp.pivot.y) * sp.size.y, 0});
            const math::Mat4 local =
                sp.uv_rotated ? pivot_shift * math::Mat4::rotation(math::Quat::axis_angle({0, 0, 1}, math::radians(90.0f))) * stand_up *
                                    math::Mat4::scale({sp.size.y, 1.0f, sp.size.x})
                              : pivot_shift * stand_up * math::Mat4::scale({sp.size.x, 1.0f, sp.size.y});
            math::Mat4 model = wt.matrix * local;
            if (sp.billboard != SpriteComponent::Billboard::None) {
                math::Vec3 pos, scale;
                math::Quat rot;
                math::decompose(wt.matrix, pos, rot, scale);
                math::Mat4 facing;
                if (sp.billboard == SpriteComponent::Billboard::Upright) {
                    const math::Vec3 to_camera = camera.position - pos;
                    const float yaw = std::atan2(to_camera.x, to_camera.z);
                    facing = math::Mat4::rotation(math::Quat::axis_angle({0, 1, 0}, std::isfinite(yaw) ? yaw : 0.0f));
                } else {
                    facing.c[0] = {camera_basis.c[0].xyz(), 0.0f};
                    facing.c[1] = {camera_basis.c[1].xyz(), 0.0f};
                    facing.c[2] = {camera_basis.c[2].xyz(), 0.0f};
                }
                // Keep the transform's roll about the card's normal (spinning pickups, tilted signs).
                const float roll = math::to_euler(rot).z;
                model = math::Mat4::translation(pos) * facing * math::Mat4::rotation(math::Quat::axis_angle({0, 0, 1}, roll)) *
                        math::Mat4::scale(scale) * local;
            }
            const std::uint64_t motion_id = ((entity.bits() + 1) * 0x9E3779B97F4A7C15ull) ^ 0x5157u;
            renderer.submit(*card, m, model, motion_id ? motion_id : 1);
            ++stats.sprites;
        });
    }

    // World-space text (ADR-0424): cached text textures on double-sided cards, like 3D sprites.
    assets.trim_world_text();
    if (w.count<gameplay::TextRenderComponent>() > 0) {
        const gameui::Localization* loc = gameui::localization_of(scene);
        const render::GpuMesh* card = assets.primitive("plane");
        const math::Mat4 camera_basis = math::inverse(camera.view);
        const math::Mat4 stand_up = math::Mat4::rotation(math::Quat::axis_angle({1, 0, 0}, math::radians(90.0f)));
        w.each<gameplay::TextRenderComponent, WorldTransform>([&](Entity entity, const gameplay::TextRenderComponent& tr,
                                                                 const WorldTransform& wt) {
            if (!tr.visible || (tr.text.empty() && tr.key.empty()) || !(tr.size > 0) || !std::isfinite(tr.size) || tr.color.a <= 0) return;
            if (!card) {
                ++stats.missing_assets;
                return;
            }
            const float wrap = tr.max_width > 0 && std::isfinite(tr.max_width) ? tr.max_width / tr.size : 0.0f;
            const std::string shown = gameui::shown_text(tr, loc);
            if (shown.empty()) return;
            auto text = assets.world_text(shown, tr.bold, static_cast<std::uint8_t>(tr.align), wrap, tr.font);
            if (!text) return; // only blank text has nothing to draw
            const float mpp = tr.size / (*text)->pixels_per_line; // metres per texel
            const float cw = static_cast<float>((*text)->width) * mpp, ch = static_cast<float>((*text)->height) * mpp;
            render::Material m;
            m.base_color_texture = (*text)->texture;
            const float gain = tr.unlit ? std::max(0.0f, std::isfinite(tr.intensity) ? tr.intensity : 1.0f) : 1.0f;
            m.base_color = {tr.color.r * gain, tr.color.g * gain, tr.color.b * gain, std::clamp(tr.color.a, 0.0f, 1.0f)};
            m.metallic = 0.0f;
            m.roughness = 0.9f;
            m.unlit = tr.unlit;
            m.double_sided = true;
            m.cast_shadows = tr.cast_shadows;
            m.blend = render::MaterialBlend::Alpha;
            const math::Vec2 pivot{std::clamp(tr.pivot.x, 0.0f, 1.0f), std::clamp(tr.pivot.y, 0.0f, 1.0f)};
            const math::Mat4 local = math::Mat4::translation({(0.5f - pivot.x) * cw, (0.5f - pivot.y) * ch, 0}) * stand_up *
                                     math::Mat4::scale({cw, 1.0f, ch});
            math::Mat4 model = wt.matrix * local;
            if (tr.billboard != gameplay::TextRenderComponent::Billboard::None) {
                math::Vec3 pos, scale;
                math::Quat rot;
                math::decompose(wt.matrix, pos, rot, scale);
                math::Mat4 facing;
                if (tr.billboard == gameplay::TextRenderComponent::Billboard::Upright) {
                    const math::Vec3 to_camera = camera.position - pos;
                    const float yaw = std::atan2(to_camera.x, to_camera.z);
                    facing = math::Mat4::rotation(math::Quat::axis_angle({0, 1, 0}, std::isfinite(yaw) ? yaw : 0.0f));
                } else {
                    facing.c[0] = {camera_basis.c[0].xyz(), 0.0f};
                    facing.c[1] = {camera_basis.c[1].xyz(), 0.0f};
                    facing.c[2] = {camera_basis.c[2].xyz(), 0.0f};
                }
                model = math::Mat4::translation(pos) * facing * math::Mat4::scale(scale) * local;
            }
            const std::uint64_t motion_id = ((entity.bits() + 1) * 0x9E3779B97F4A7C15ull) ^ 0x7e47u;
            renderer.submit(*card, m, model, motion_id ? motion_id : 1);
            ++stats.world_texts;
        });
    }

    std::vector<particles::EmitterView> emitters;
    std::vector<particles::Billboard> stretched;
    particles::gather(scene, emitters);
    std::erase_if(emitters, [](const particles::EmitterView& v) { return !v.emitter->visible; }); // ADR-1554
    {
        // Particle lights (ADR-0347): the kMaxParticleLights nearest to the camera, unshadowed.
        constexpr std::size_t kMaxParticleLights = 64;
        std::vector<particles::ParticleLight> plights;
        for (const particles::EmitterView& v : emitters) plights.insert(plights.end(), v.lights.begin(), v.lights.end());
        const auto dist2 = [&](const particles::ParticleLight& l) {
            const math::Vec3 d = l.position - camera.position;
            return math::dot(d, d);
        };
        if (plights.size() > kMaxParticleLights) {
            std::nth_element(plights.begin(), plights.begin() + kMaxParticleLights, plights.end(),
                             [&](const auto& a, const auto& b) { return dist2(a) < dist2(b); });
            plights.resize(kMaxParticleLights);
        }
        for (const particles::ParticleLight& l : plights) {
            render::PointLight p;
            p.position = l.position;
            p.color = l.color;
            p.intensity = l.intensity;
            p.range = l.range;
            p.cast_shadows = false;
            renderer.add_point_light(p);
        }
        stats.particle_lights = static_cast<std::uint32_t>(plights.size());
    }
    for (const particles::EmitterView& v : emitters) {
        render::ParticleMaterial pm;
        pm.blend = v.emitter->blend == particles::Blend::Additive ? render::ParticleBlend::Additive : render::ParticleBlend::Alpha;
        pm.softness = v.emitter->softness;
        pm.lit = v.emitter->lit;
        if (v.emitter->texture.is_nil()) {
            if (v.emitter->builtin_texture != particles::BuiltinTexture::SoftDisc)
                pm.texture = assets.context().builtin_particle(static_cast<render::BuiltinParticleTexture>(v.emitter->builtin_texture));
        } else {
            auto tex = assets.texture(v.emitter->texture);
            if (tex) pm.texture = *tex;
            else if (tex.error().code == ErrorCode::Pending) {
                ++stats.loading_assets;
                continue;
            } else ++stats.missing_assets;
        }
        // Trails sample the texture along their length; a built-in flipbook is a frame grid, so
        // they keep the soft disc (ADR-0987).
        render::ParticleMaterial trail_pm = pm;
        if (v.emitter->texture.is_nil()) trail_pm.texture = {};
        if (v.gpu != nullptr) {
            // GPU emitter (ADR-0097): the renderer simulates and draws it from the spawn records.
            static_assert(sizeof(particles::GpuSpawnRecord) == sizeof(render::GpuParticleSpawnRecord));
            static_assert(sizeof(particles::GpuParticle) == sizeof(render::GpuParticleSpawn));
            const particles::ParticleEmitterComponent& e = *v.emitter;
            const particles::GpuEmitterView& gv = *v.gpu;
            const auto finite = [](float x) { return std::isfinite(x) ? x : 0.0f; };
            render::GpuParticleEmitter g;
            g.key = gv.key;
            g.instance = gv.instance;
            g.generation = gv.generation;
            g.capacity = gv.capacity;
            g.alive = gv.alive;
            g.time = gv.time;
            g.spawned = gv.spawned;
            g.records = {reinterpret_cast<const render::GpuParticleSpawnRecord*>(gv.records.data()), gv.records.size()};
            render::GpuParticleParams& p = g.params;
            p.world = gv.world;
            p.gravity_drag = {e.gravity.x, e.gravity.y, e.gravity.z, std::max(0.0f, finite(e.drag))};
            p.turbulence = {finite(e.turbulence), 2.0f * math::kPi * std::max(0.0f, finite(e.turbulence_frequency)), finite(e.turbulence_speed),
                            particles::turbulence_phase(e, gv.time)};
            p.size = {e.size_start, e.size_end, std::max(0.0f, e.intensity), e.velocity_stretch > 0 ? finite(e.velocity_stretch) : 0.0f};
            p.color_start = {e.color_start.r, e.color_start.g, e.color_start.b, e.color_start.a};
            p.color_end = {e.color_end.r, e.color_end.g, e.color_end.b, e.color_end.a};
            p.flipbook = {static_cast<float>(particles::flipbook_columns_used(e)), static_cast<float>(particles::flipbook_rows_used(e)),
                          static_cast<float>(particles::flipbook_frame_count(e)), e.flipbook_fps > 0 ? finite(e.flipbook_fps) : 0.0f};
            p.collision = {std::clamp(finite(e.bounce), 0.0f, 1.0f), std::clamp(finite(e.friction), 0.0f, 1.0f),
                           std::max(0.0f, finite(e.collision_thickness)), 0.0f};
            const std::size_t ck = std::min(e.color_over_life.size(), particles::kMaxCurveKeys);
            p.color_keys = static_cast<std::uint32_t>(ck);
            for (std::size_t k = 0; k < ck; ++k) {
                const auto& key = e.color_over_life[k];
                p.color_key[k] = {key.color.r, key.color.g, key.color.b, key.color.a};
                p.color_time[k] = key.time;
            }
            const std::size_t sk = std::min(e.size_over_life.size(), particles::kMaxCurveKeys);
            p.size_keys = static_cast<std::uint32_t>(sk);
            for (std::size_t k = 0; k < sk; ++k) {
                p.size_time[k] = e.size_over_life[k].x;
                p.size_value[k] = e.size_over_life[k].y;
            }
            const auto curve = [](const std::vector<math::Vec2>& c, std::uint32_t& n, std::array<float, 8>& times, std::array<float, 8>& values) {
                n = static_cast<std::uint32_t>(std::min(c.size(), particles::kMaxCurveKeys));
                for (std::uint32_t k = 0; k < n; ++k) {
                    times[k] = c[k].x;
                    values[k] = c[k].y;
                }
            };
            curve(e.speed_over_life, p.speed_keys, p.speed_time, p.speed_value); // ADR-0211
            curve(e.spin_over_life, p.spin_keys, p.spin_time, p.spin_value);
            p.world_space = e.world_space;
            p.collide = e.collision;
            p.flipbook_blend = e.flipbook_blend;
            p.tint_min = {e.tint_min.r, e.tint_min.g, e.tint_min.b, e.tint_min.a}; // ADR-0346
            p.tint_max = {e.tint_max.r, e.tint_max.g, e.tint_max.b, e.tint_max.a};
            p.field_count = static_cast<std::uint32_t>(std::min(gv.fields.size(), particles::kMaxForceFields));
            for (std::uint32_t f = 0; f < p.field_count; ++f) {
                const particles::ForceField& ff = gv.fields[f];
                p.field_pos[f] = {ff.position.x, ff.position.y, ff.position.z, ff.strength};
                p.field_axis[f] = {ff.axis.x, ff.axis.y, ff.axis.z, ff.radius};
                p.field_misc[f] = {static_cast<float>(ff.kind), ff.falloff ? 1.0f : 0.0f, ff.pull, 0.0f};
                p.field_right[f] = {ff.right.x, ff.right.y, ff.right.z, ff.shape == particles::ForceFieldShape::Box ? 1.0f : 0.0f};
                p.field_half[f] = {ff.half_extents.x, ff.half_extents.y, ff.half_extents.z, 0.0f};
            }
            if (e.trail_lifetime > 0 && std::isfinite(e.trail_lifetime)) { // trails (ADR-0110)
                p.trail_points = std::clamp<std::uint32_t>(e.trail_max_points, 2, 64);
                p.trail = {e.trail_lifetime, std::max(0.0f, finite(e.trail_min_distance)), std::max(0.0f, finite(e.trail_width)),
                           std::max(0.0f, finite(e.trail_width_end))};
                p.trail_alpha_end = std::clamp(finite(e.trail_alpha_end), 0.0f, 1.0f);
                p.trail_billboards = e.trail_billboards;
            }
            g.material = pm;
            g.bounds = v.bounds;
            renderer.submit_gpu_particles(g);
            if (gv.alive > 0) ++stats.particle_emitters;
            stats.particles += gv.alive;
            continue;
        }
        if (!v.mesh_transforms.empty()) {
            // Mesh particles (ADR-0215): instanced lit meshes through the opaque path (culled,
            // LOD-selected and shadowed per instance like submit_instances() props).
            const particles::ParticleEmitterComponent& e = *v.emitter;
            const render::GpuMesh* mesh = nullptr;
            render::Material m;
            m.base_color = {e.color_start.r, e.color_start.g, e.color_start.b, 1.0f};
            m.roughness = 0.6f;
            if (!e.mesh_asset.is_nil()) {
                auto model = assets.model(e.mesh_asset);
                if (!model && model.error().code == ErrorCode::Pending) {
                    ++stats.loading_assets;
                    continue;
                }
                if (!model || e.mesh_index >= (*model)->meshes.size()) {
                    ++stats.missing_assets;
                    continue;
                }
                mesh = &(*model)->meshes[e.mesh_index];
                m = (*model)->mesh_materials[e.mesh_index];
            } else {
                mesh = assets.primitive(e.mesh_primitive);
                if (!mesh) {
                    ++stats.missing_assets;
                    continue;
                }
            }
            if (!e.mesh_material.is_nil()) {
                if (auto mat = assets.material(e.mesh_material); mat) m = *mat;
                else ++stats.missing_assets;
            }
            m.cast_shadows = e.mesh_cast_shadows;
            renderer.submit_instances(*mesh, m, v.mesh_transforms);
            if (!v.ribbon_strips.empty()) {
                renderer.submit_ribbons({reinterpret_cast<const render::RibbonPoint*>(v.ribbon_points.data()), v.ribbon_points.size()},
                                        v.ribbon_strips, trail_pm, v.bounds);
                stats.particle_trails += static_cast<std::uint32_t>(v.ribbon_strips.size());
            }
            ++stats.particle_emitters;
            stats.particles += static_cast<std::uint32_t>(v.mesh_transforms.size());
            stats.particle_meshes += static_cast<std::uint32_t>(v.mesh_transforms.size());
            continue;
        }
        // Billboard and ParticleInstance share one 48-byte layout (position+size, colour, rotation).
        static_assert(sizeof(particles::Billboard) == sizeof(render::ParticleInstance));
        std::span<const render::ParticleInstance> instances(reinterpret_cast<const render::ParticleInstance*>(v.billboards.data()),
                                                            v.billboards.size());
        if (!v.velocities.empty()) {
            // Stretched particles: aim each one along its on-screen motion for this camera.
            stretched.assign(v.billboards.begin(), v.billboards.end());
            for (std::size_t i = 0; i < stretched.size(); ++i) particles::aim_stretched(stretched[i], v.velocities[i], camera.view);
            instances = {reinterpret_cast<const render::ParticleInstance*>(stretched.data()), stretched.size()};
        }
        renderer.submit_particles(instances, pm, v.bounds);
        if (!v.ribbon_strips.empty()) {
            static_assert(sizeof(particles::RibbonPoint) == sizeof(render::RibbonPoint));
            renderer.submit_ribbons({reinterpret_cast<const render::RibbonPoint*>(v.ribbon_points.data()), v.ribbon_points.size()},
                                    v.ribbon_strips, trail_pm, v.bounds);
            stats.particle_trails += static_cast<std::uint32_t>(v.ribbon_strips.size());
        }
        ++stats.particle_emitters;
        stats.particles += static_cast<std::uint32_t>(v.billboards.size());
    }
    // Line renderers (ADR-0421): camera-facing ribbons through each line's points.
    {
        static_assert(sizeof(gameplay::LinePoint) == sizeof(render::RibbonPoint));
        std::vector<gameplay::LinePoint> line_pts;
        w.each<gameplay::LineRendererComponent, WorldTransform>([&](const gameplay::LineRendererComponent& line,
                                                                   const WorldTransform& wt) {
            line_pts.clear();
            math::Aabb box{{FLT_MAX, FLT_MAX, FLT_MAX}, {-FLT_MAX, -FLT_MAX, -FLT_MAX}};
            const std::size_t n = gameplay::line_points(line, wt.matrix, line_pts, box);
            if (n < 2) return;
            render::ParticleMaterial lm;
            lm.blend = line.additive ? render::ParticleBlend::Additive : render::ParticleBlend::Alpha;
            lm.softness = std::max(0.0f, std::isfinite(line.softness) ? line.softness : 0.0f);
            if (!line.texture.is_nil()) {
                auto tex = assets.texture(line.texture);
                if (tex) lm.texture = *tex;
                else if (tex.error().code == ErrorCode::Pending) ++stats.loading_assets;
                else ++stats.missing_assets;
            }
            const std::uint32_t strip = static_cast<std::uint32_t>(n);
            renderer.submit_ribbons({reinterpret_cast<const render::RibbonPoint*>(line_pts.data()), n}, {&strip, 1}, lm, box);
            ++stats.line_renderers;
        });
        // Trail renderers (ADR-0970): the same ribbons through the path the entity travelled.
        w.each<gameplay::TrailRendererComponent, WorldTransform>([&](const gameplay::TrailRendererComponent& trail,
                                                                    const WorldTransform& wt) {
            line_pts.clear();
            math::Aabb box{{FLT_MAX, FLT_MAX, FLT_MAX}, {-FLT_MAX, -FLT_MAX, -FLT_MAX}};
            const std::size_t n = gameplay::trail_points(trail, wt.matrix.transform_point({}), line_pts, box);
            if (n < 2) return;
            render::ParticleMaterial lm;
            lm.blend = trail.additive ? render::ParticleBlend::Additive : render::ParticleBlend::Alpha;
            lm.softness = std::max(0.0f, std::isfinite(trail.softness) ? trail.softness : 0.0f);
            if (!trail.texture.is_nil()) {
                auto tex = assets.texture(trail.texture);
                if (tex) lm.texture = *tex;
                else if (tex.error().code == ErrorCode::Pending) ++stats.loading_assets;
                else ++stats.missing_assets;
            }
            const std::uint32_t strip = static_cast<std::uint32_t>(n);
            renderer.submit_ribbons({reinterpret_cast<const render::RibbonPoint*>(line_pts.data()), n}, {&strip, 1}, lm, box);
            ++stats.trail_renderers;
        });
    }
    // Strand grooms (ADR-0370); left out of reflection probe captures, kept in previews (ADR-2496).
    if (!assets.capturing_probes() || assets.grooms_in_capture())
        assets.grooms().extract(scene, assets, renderer, camera, renderer.last_render_height(), assets.job_system(), stats,
                                &sun, &env);
    return stats;
}

std::uint32_t extract_lights_2d(Scene& scene, render::SpriteBatch& batch) {
    bool any = false;
    math::Color ambient{0, 0, 0, 1};
    std::vector<render::Light2D> lights;
    scene.world().each<gameplay::Light2DComponent, WorldTransform>([&](const gameplay::Light2DComponent& l, const WorldTransform& wt) {
        if (!l.enabled) return;
        any = true;
        const float k = std::isfinite(l.intensity) ? std::max(l.intensity, 0.0f) : 0.0f;
        if (l.type == gameplay::Light2DComponent::Type::Global) {
            ambient = {ambient.r + l.color.r * k, ambient.g + l.color.g * k, ambient.b + l.color.b * k, 1};
            return;
        }
        render::Light2D out;
        out.type = l.type == gameplay::Light2DComponent::Type::Spot ? render::Light2D::Type::Spot : render::Light2D::Type::Point;
        const math::Vec3 p = wt.matrix.transform_point({});
        out.position = {p.x, p.y};
        const math::Vec3 ax = wt.matrix.transform_vector({1, 0, 0}), ay = wt.matrix.transform_vector({0, 1, 0});
        const float scale = std::max(math::length(math::Vec2{ax.x, ax.y}), math::length(math::Vec2{ay.x, ay.y}));
        out.radius = l.radius * (scale > 0.0f ? scale : 1.0f);
        out.color = l.color;
        out.intensity = k;
        out.direction = {-ay.x, -ay.y};
        const float outer = std::isfinite(l.outer_angle_degrees) ? std::clamp(l.outer_angle_degrees, 0.1f, 180.0f) : 40.0f;
        out.outer_angle = math::radians(outer);
        out.inner_angle = math::radians(std::isfinite(l.inner_angle_degrees) ? std::clamp(l.inner_angle_degrees, 0.0f, outer) : outer);
        out.falloff = l.falloff;
        out.height = l.height * (scale > 0.0f ? scale : 1.0f);
        out.shadows = l.shadows;
        out.shadow_strength = l.shadow_strength;
        out.shadow_softness = std::isfinite(l.shadow_softness) ? std::max(l.shadow_softness, 0.0f) * (scale > 0.0f ? scale : 1.0f) : 0.0f;
        lights.push_back(out);
    });
    if (!any) return 0;
    batch.set_lighting(ambient);
    bool shadowed = false;
    for (const auto& l : lights) {
        batch.add_light(l);
        shadowed |= l.shadows;
    }
    // Shadow casters (ADR-0255): only gathered when a light uses them. Outlines are local XY
    // polygons through the full transform; empty outlines take the Sprite rectangle.
    if (shadowed) {
        std::vector<math::Vec2> pts;
        scene.world().each<gameplay::ShadowCaster2DComponent, WorldTransform>(
            [&](Entity e, const gameplay::ShadowCaster2DComponent& c, const WorldTransform& wt) {
                if (!c.enabled) return;
                // A hidden sprite casts no shadow either (Trigger Hide, ADR-0394).
                if (const auto* hidden = scene.world().get<SpriteComponent>(e); hidden && !hidden->visible) return;
                pts.clear();
                const auto add = [&](math::Vec2 q) {
                    const math::Vec3 w = wt.matrix.transform_point({q.x, q.y, 0});
                    pts.push_back({w.x, w.y});
                };
                if (c.outline.size() >= 3) {
                    for (const math::Vec2 q : c.outline) add(q);
                } else {
                    math::Vec2 size{1, 1}, pivot{0.5f, 0.5f};
                    if (const auto* sp = scene.world().get<SpriteComponent>(e)) {
                        size = sp->size;
                        pivot = sp->pivot;
                    }
                    const math::Vec2 lo{-pivot.x * size.x, -pivot.y * size.y};
                    add(lo);
                    add({lo.x + size.x, lo.y});
                    add({lo.x + size.x, lo.y + size.y});
                    add({lo.x, lo.y + size.y});
                }
                batch.add_shadow_caster(pts, c.self_shadow);
            });
    }
    return static_cast<std::uint32_t>(lights.size());
}

std::uint32_t extract_sprites(Scene& scene, GpuAssetCache& assets, render::SpriteBatch& batch) {
    std::uint32_t count = 0;
    (void)assets.pump();
    (void)extract_lights_2d(scene, batch);
    scene.world().each<SpriteComponent, WorldTransform>([&](const SpriteComponent& s, const WorldTransform& wt) {
        if (!s.visible) return;
        render::Sprite sp;
        if (!s.texture_asset.is_nil()) {
            auto tex = assets.texture(s.texture_asset);
            if (tex) sp.texture = *tex;
            else if (tex.error().code == ErrorCode::Pending) return; // a white quad would flash
            sp.nearest = assets.texture_nearest(s.texture_asset);
        }
        if (!s.normal_map_asset.is_nil() && !s.unlit) {
            auto nmap = assets.texture(s.normal_map_asset); // pending: drawn flat until it arrives
            if (nmap) sp.normal_map = *nmap;
        }
        math::Vec3 pos, scale;
        math::Quat rot;
        math::decompose(wt.matrix, pos, rot, scale);
        sp.position = {pos.x, pos.y};
        sp.size = {s.size.x * scale.x, s.size.y * scale.y};
        sp.rotation = math::to_euler(rot).z;
        sp.origin = s.pivot;
        sp.color = s.tint;
        sp.layer = s.layer;
        sp.flip_x = s.flip_x;
        sp.flip_y = s.flip_y;
        sp.uv = s.uv;
        sp.uv_rotated = s.uv_rotated;
        sp.lit = !s.unlit;
        batch.draw(sp);
        ++count;
    });
    // Tilemaps: one sprite per painted cell, through the map's transform.
    scene.world().each<tilemap::TilemapComponent, tilemap::TilemapRuntime, WorldTransform>(
        [&](const tilemap::TilemapComponent& map, const tilemap::TilemapRuntime& rt, const WorldTransform& wt) {
            if (!map.visible || !rt.tileset || map.cells.empty()) return;
            const tilemap::Tileset& ts = *rt.tileset;
            rhi::TextureHandle texture{};
            bool nearest = false;
            if (!ts.texture.is_nil()) {
                auto tex = assets.texture(ts.texture);
                if (tex) texture = *tex;
                nearest = assets.texture_nearest(ts.texture);
            }
            math::Vec3 pos, scale;
            math::Quat rot;
            math::decompose(wt.matrix, pos, rot, scale);
            const float rotation = math::to_euler(rot).z;
            const math::Vec2 size{map.cell_size.x * scale.x, map.cell_size.y * scale.y};
            const std::uint32_t tiles = ts.tile_count();
            const bool animated = !ts.animations.empty();
            // Camera culling (ADR-0256): the view rectangle in the map's local plane gives a cell
            // range, padded by one cell. Small ranges look cells up directly; otherwise every
            // painted cell is tested against the range.
            bool cull = std::isfinite(map.cell_size.x) && std::isfinite(map.cell_size.y) && map.cell_size.x > 0.0f &&
                        map.cell_size.y > 0.0f;
            std::int64_t cx0 = 0, cx1 = -1, cy0 = 0, cy1 = -1;
            if (cull) {
                const math::Mat4 inv = math::inverse(wt.matrix);
                const math::Vec2 lo = batch.view_min(), hi = batch.view_max();
                double lx0 = std::numeric_limits<double>::infinity(), ly0 = lx0, lx1 = -lx0, ly1 = -lx0;
                for (const math::Vec2 c : {lo, math::Vec2{hi.x, lo.y}, hi, math::Vec2{lo.x, hi.y}}) {
                    const math::Vec3 q = inv.transform_point({c.x, c.y, 0});
                    lx0 = std::min(lx0, static_cast<double>(q.x));
                    lx1 = std::max(lx1, static_cast<double>(q.x));
                    ly0 = std::min(ly0, static_cast<double>(q.y));
                    ly1 = std::max(ly1, static_cast<double>(q.y));
                }
                constexpr double lim = 2147483647.0;
                cull = std::isfinite(lx0) && std::isfinite(lx1) && std::isfinite(ly0) && std::isfinite(ly1);
                if (cull) {
                    const auto cell_of = [&](double v, float cell) {
                        return static_cast<std::int64_t>(std::clamp(std::floor(v / cell), -lim, lim));
                    };
                    cx0 = cell_of(lx0, map.cell_size.x) - 1;
                    cx1 = cell_of(lx1, map.cell_size.x) + 1;
                    cy0 = cell_of(ly0, map.cell_size.y) - 1;
                    cy1 = cell_of(ly1, map.cell_size.y) + 1;
                    // Padding may step one past the int32 key range; keep the range representable.
                    const auto key_range = [](std::int64_t v) {
                        return std::clamp<std::int64_t>(v, std::numeric_limits<std::int32_t>::min(),
                                                        std::numeric_limits<std::int32_t>::max());
                    };
                    cx0 = key_range(cx0);
                    cx1 = key_range(cx1);
                    cy0 = key_range(cy0);
                    cy1 = key_range(cy1);
                }
            }
            const auto emit = [&](std::uint64_t key, const tilemap::Cell& cell) {
                if (cell.tile < 0 || static_cast<std::uint32_t>(cell.tile) >= tiles) return;
                const math::Vec3 local{(static_cast<float>(tilemap::key_x(key)) + 0.5f) * map.cell_size.x,
                                       (static_cast<float>(tilemap::key_y(key)) + 0.5f) * map.cell_size.y, 0.0f};
                const math::Vec3 p = wt.matrix.transform_point(local);
                render::Sprite sp;
                sp.texture = texture;
                sp.nearest = nearest;
                sp.position = {p.x, p.y};
                // Quarter turns (ADR-2685): the quad turns with the tile, so an odd turn swaps its
                // sides and the turned quad still covers the cell.
                const std::uint8_t quarter = cell.rotation & 3u;
                sp.size = (quarter & 1u) != 0 ? math::Vec2{size.y, size.x} : size;
                sp.rotation = rotation + static_cast<float>(quarter) * (0.5f * math::kPi);
                sp.origin = {0.5f, 0.5f};
                sp.color = map.tint;
                sp.layer = map.layer;
                sp.flip_x = cell.flip_x;
                sp.flip_y = cell.flip_y;
                // Animated tiles (ADR-2704) swap the frame, keeping the cell's flips and turn.
                const auto painted = static_cast<std::uint32_t>(cell.tile);
                sp.uv = ts.tile_uv(animated ? ts.animated_tile(painted, rt.time) : painted);
                sp.lit = true;
                batch.draw(sp);
                ++count;
            };
            const double range = cull ? static_cast<double>(cx1 - cx0 + 1) * static_cast<double>(cy1 - cy0 + 1) : 0.0;
            if (cull && range < static_cast<double>(map.cells.size())) {
                for (std::int64_t y = cy0; y <= cy1; ++y)
                    for (std::int64_t x = cx0; x <= cx1; ++x) {
                        const std::uint64_t key = tilemap::cell_key(static_cast<std::int32_t>(x), static_cast<std::int32_t>(y));
                        if (const auto it = map.cells.find(key); it != map.cells.end()) emit(key, it->second);
                    }
            } else {
                for (const auto& [key, cell] : map.cells) {
                    if (cull) {
                        const std::int64_t x = tilemap::key_x(key), y = tilemap::key_y(key);
                        if (x < cx0 || x > cx1 || y < cy0 || y > cy1) continue;
                    }
                    emit(key, cell);
                }
            }
        });
    // 2D particles: one sprite per billboard on the emitter's layer (XY plane, Z ignored).
    std::vector<particles::EmitterView> emitters;
    particles::gather(scene, emitters);
    std::erase_if(emitters, [](const particles::EmitterView& v) { return !v.emitter->visible; }); // ADR-1554
    for (const particles::EmitterView& v : emitters) {
        if (v.gpu != nullptr) continue; // GPU particles are 3D only (ADR-0097)
        rhi::TextureHandle texture = assets.context().builtin_particle(static_cast<render::BuiltinParticleTexture>(v.emitter->builtin_texture));
        bool nearest = false;
        if (!v.emitter->texture.is_nil()) {
            auto tex = assets.texture(v.emitter->texture);
            if (tex) texture = *tex;
            else if (tex.error().code == ErrorCode::Pending) continue;
            nearest = assets.texture_nearest(v.emitter->texture);
        }
        for (const particles::Billboard& b : v.billboards) {
            render::Sprite sp;
            sp.texture = texture;
            sp.nearest = nearest;
            sp.position = {b.position.x, b.position.y};
            sp.size = {b.size, b.aspect > 0.0f ? b.size * b.aspect : b.size};
            sp.rotation = b.rotation;
            sp.uv = particles::flipbook_uv(b);
            sp.color = {std::min(b.color.r, 1.0f), std::min(b.color.g, 1.0f), std::min(b.color.b, 1.0f), b.color.a};
            sp.layer = v.emitter->layer;
            sp.additive = v.emitter->blend == particles::Blend::Additive;
            sp.lit = true; // additive particles stay emissive (never lit)
            batch.draw(sp);
            ++count;
        }
        // Trails: one sprite per segment, its up axis along the segment (x across, y along the trail).
        const bool textured = !v.emitter->texture.is_nil();
        std::uint32_t at = 0;
        for (const std::uint32_t n : v.ribbon_strips) {
            for (std::uint32_t k = at; k + 1 < at + n; ++k) {
                const particles::RibbonPoint& a = v.ribbon_points[k];
                const particles::RibbonPoint& b = v.ribbon_points[k + 1];
                const math::Vec2 d{b.position.x - a.position.x, b.position.y - a.position.y};
                const float len = std::sqrt(d.x * d.x + d.y * d.y);
                const float w = 0.5f * (a.width + b.width);
                if (len <= 1e-6f || w <= 0.0f) continue;
                render::Sprite sp;
                sp.texture = textured ? texture : assets.context().soft_particle();
                sp.nearest = nearest;
                sp.position = {0.5f * (a.position.x + b.position.x), 0.5f * (a.position.y + b.position.y)};
                // Segments meet end to end (no overlap, which would double up under additive
                // blending); sharp bends leave small wedge gaps.
                sp.size = {w, len};
                sp.rotation = std::atan2(-d.x, d.y);
                sp.uv = textured ? math::Vec4{0, b.v, 1, a.v} : math::Vec4{0, 0.5f, 1, 0.5f};
                const auto ch = [](float x, float y) { return std::min(0.5f * (x + y), 1.0f); };
                sp.color = {ch(a.color.r, b.color.r), ch(a.color.g, b.color.g), ch(a.color.b, b.color.b), 0.5f * (a.color.a + b.color.a)};
                sp.layer = v.emitter->layer;
                sp.additive = v.emitter->blend == particles::Blend::Additive;
                sp.lit = true;
                batch.draw(sp);
                ++count;
            }
            at += n;
        }
    }
    return count;
}

} // namespace gamut::runtime
