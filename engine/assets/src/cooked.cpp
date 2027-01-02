// SPDX-License-Identifier: Apache-2.0
#include "gamut/assets/cooked.hpp"

#include <cmath>

#include <cstring>
#include <string>

#include "gamut/assets/binary.hpp"
#include "gamut/assets/pose_network.hpp"
#include "gamut/assets/skeleton.hpp"
#include "gamut/render/virtual_geometry.hpp"

#include <format>

namespace gamut::assets {

namespace {
constexpr char kMagic[5] = {'V', 'C', 'O', 'O', 'K'};
// Hard limits keep corrupted files from triggering huge allocations.
constexpr std::uint32_t kMaxTextureDim = 16384;
constexpr std::uint64_t kMaxItems = 1u << 20;

void write_header(BinaryWriter& w, const CookedHeader& h) {
    for (const char c : kMagic) w.u8(static_cast<std::uint8_t>(c));
    w.u32(kCookedFormatVersion);
    w.u8(static_cast<std::uint8_t>(h.kind));
    w.u64(h.key);
    w.u32(static_cast<std::uint32_t>(h.dependencies.size()));
    for (const auto& d : h.dependencies) {
        w.str(d.path);
        w.u64(d.hash);
    }
}

bool parse_header(BinaryReader& r, CookedHeader& h) {
    for (const char c : kMagic) {
        std::uint8_t b = 0;
        if (!r.u8(b) || b != static_cast<std::uint8_t>(c)) return false;
    }
    std::uint8_t kind = 0;
    std::uint32_t deps = 0;
    if (!r.u32(h.version) || !r.u8(kind) || !r.u64(h.key) || !r.u32(deps) || deps > 4096) return false;
    if (kind > static_cast<std::uint8_t>(AssetKind::Scene)) return false;
    h.kind = static_cast<AssetKind>(kind);
    h.dependencies.resize(deps);
    for (auto& d : h.dependencies) {
        if (!r.str(d.path, 4096) || !r.u64(d.hash)) return false;
    }
    return true;
}

void write_texture_body(BinaryWriter& w, const CookedTexture& t) {
    w.str(t.name);
    w.u8(t.srgb ? 1 : 0);
    w.u32(static_cast<std::uint32_t>(t.mips.size()));
    for (const auto& m : t.mips) {
        w.u32(m.width);
        w.u32(m.height);
        w.u8(m.pixels.empty() ? 0 : 1); // v9: 0 = level stored only in the compressed variants
        if (!m.pixels.empty()) w.raw(m.pixels);
    }
    w.u8(t.hdr ? 1 : 0);
    if (t.hdr) {
        w.u32(t.hdr_width);
        w.u32(t.hdr_height);
        w.raw({reinterpret_cast<const std::uint8_t*>(t.hdr_pixels.data()), t.hdr_pixels.size() * 2});
        for (const auto& c : t.sh) {
            w.f32(c.x);
            w.f32(c.y);
            w.f32(c.z);
        }
    }
    w.u32(static_cast<std::uint32_t>(t.compressed.size()));
    for (const auto& v : t.compressed) {
        w.u8(static_cast<std::uint8_t>(v.codec));
        for (const auto& level : v.levels) w.raw(level);
    }
}

bool read_texture_body(BinaryReader& r, CookedTexture& t, const VariantFilter* keep = nullptr) {
    std::uint32_t mips = 0;
    if (!r.str(t.name) || !r.boolean(t.srgb) || !r.u32(mips) || mips == 0 || mips > 16) return false;
    t.mips.resize(mips);
    for (auto& m : t.mips) {
        if (!r.u32(m.width) || !r.u32(m.height)) return false;
        if (m.width == 0 || m.height == 0 || m.width > kMaxTextureDim || m.height > kMaxTextureDim) return false;
        std::uint8_t stored = 0;
        if (!r.u8(stored) || stored > 1) return false;
        if (stored == 0) continue;
        if (!r.raw(m.pixels, std::uint64_t{m.width} * m.height * 4)) return false;
        if (m.pixels.size() != std::size_t{m.width} * m.height * 4) return false;
    }
    if (!r.boolean(t.hdr)) return false;
    if (t.hdr) {
        if (!r.u32(t.hdr_width) || !r.u32(t.hdr_height)) return false;
        if (t.hdr_width == 0 || t.hdr_height == 0 || t.hdr_width > kMaxTextureDim || t.hdr_height > kMaxTextureDim) return false;
        std::vector<std::uint8_t> raw;
        const std::uint64_t bytes = std::uint64_t{t.hdr_width} * t.hdr_height * 8;
        if (!r.raw(raw, bytes) || raw.size() != bytes) return false;
        t.hdr_pixels.resize(raw.size() / 2);
        std::memcpy(t.hdr_pixels.data(), raw.data(), raw.size());
        for (auto& c : t.sh)
            if (!r.f32(c.x) || !r.f32(c.y) || !r.f32(c.z) || !std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(c.z))
                return false;
    }
    std::uint32_t variants = 0;
    if (!r.u32(variants) || variants > 8) return false;
    // Variants are located first and copied after, so a filter can keep only the one wanted.
    struct Located {
        TextureCodec codec;
        std::vector<std::span<const std::uint8_t>> levels;
    };
    std::vector<Located> found(variants);
    for (auto& v : found) {
        std::uint8_t codec = 0;
        if (!r.u8(codec) || !parse_texture_codec(to_string(static_cast<TextureCodec>(codec)))) return false;
        v.codec = static_cast<TextureCodec>(codec);
        v.levels.resize(t.mips.size());
        for (std::size_t m = 0; m < t.mips.size(); ++m) {
            const std::uint64_t bytes = rhi::mip_size_bytes(codec_format(v.codec, t.srgb), t.mips[m].width, t.mips[m].height);
            if (!r.view_raw(v.levels[m], bytes) || v.levels[m].size() != bytes) return false;
        }
    }
    std::ptrdiff_t only = -1; // the first variant the filter accepts; none = keep them all
    if (keep && *keep)
        for (std::size_t i = 0; i < found.size() && only < 0; ++i)
            if ((*keep)(found[i].codec, t.srgb)) only = static_cast<std::ptrdiff_t>(i);
    for (std::size_t i = 0; i < found.size(); ++i) {
        if (only >= 0 && static_cast<std::ptrdiff_t>(i) != only) continue;
        CompressedMips& v = t.compressed.emplace_back();
        v.codec = found[i].codec;
        v.levels.reserve(found[i].levels.size());
        for (const auto level : found[i].levels) v.levels.emplace_back(level.begin(), level.end());
    }
    // A level without RGBA8 pixels must be recoverable from a compressed variant.
    if (t.compressed.empty() && !t.has_rgba8()) return false;
    return true;
}

// read_texture_body without keeping the pixels: same validation of sizes, no copies.
bool skip_texture_body(BinaryReader& r) {
    std::string name;
    bool srgb = false;
    std::uint32_t mips = 0;
    if (!r.str(name) || !r.boolean(srgb) || !r.u32(mips) || mips == 0 || mips > 16) return false;
    std::uint32_t dims[16][2]{};
    bool all_rgba8 = true;
    for (std::uint32_t m = 0; m < mips; ++m) {
        std::uint32_t& w = dims[m][0];
        std::uint32_t& h = dims[m][1];
        if (!r.u32(w) || !r.u32(h) || w == 0 || h == 0 || w > kMaxTextureDim || h > kMaxTextureDim) return false;
        std::uint8_t stored = 0;
        if (!r.u8(stored) || stored > 1) return false;
        if (stored == 0) {
            all_rgba8 = false;
            continue;
        }
        if (!r.skip_raw(std::uint64_t{w} * h * 4)) return false;
    }
    bool hdr = false;
    if (!r.boolean(hdr)) return false;
    if (hdr) {
        std::uint32_t w = 0, h = 0;
        if (!r.u32(w) || !r.u32(h) || w == 0 || h == 0 || w > kMaxTextureDim || h > kMaxTextureDim) return false;
        if (!r.skip_raw(std::uint64_t{w} * h * 8)) return false;
        for (int i = 0; i < 9 * 3; ++i) {
            float f = 0;
            if (!r.f32(f) || !std::isfinite(f)) return false;
        }
    }
    std::uint32_t variants = 0;
    if (!r.u32(variants) || variants > 8) return false;
    for (std::uint32_t v = 0; v < variants; ++v) {
        std::uint8_t codec = 0;
        if (!r.u8(codec) || !parse_texture_codec(to_string(static_cast<TextureCodec>(codec)))) return false;
        for (std::uint32_t m = 0; m < mips; ++m) {
            const std::uint64_t bytes = rhi::mip_size_bytes(codec_format(static_cast<TextureCodec>(codec), srgb), dims[m][0], dims[m][1]);
            if (!r.skip_raw(bytes)) return false;
        }
    }
    return variants != 0 || all_rgba8;
}

void write_color(BinaryWriter& w, math::Color c) {
    w.f32(c.r);
    w.f32(c.g);
    w.f32(c.b);
    w.f32(c.a);
}
bool read_color(BinaryReader& r, math::Color& c) { return r.f32(c.r) && r.f32(c.g) && r.f32(c.b) && r.f32(c.a); }

Error corrupt(std::string_view what) {
    return make_error(ErrorCode::ParseError, std::format("cooked asset is corrupt or truncated ({})", what));
}
} // namespace

const char* to_string(AssetKind kind) noexcept {
    switch (kind) {
    case AssetKind::Texture: return "texture";
    case AssetKind::Model: return "model";
    case AssetKind::Scene: return "scene";
    case AssetKind::Script: return "script";
    case AssetKind::Audio: return "audio";
    case AssetKind::Prefab: return "prefab";
    case AssetKind::Material: return "material";
    case AssetKind::Shader: return "shader";
    case AssetKind::SpriteSheet: return "spritesheet";
    case AssetKind::Tileset: return "tileset";
    case AssetKind::Terrain: return "terrain";
    case AssetKind::BehaviorTree: return "behavior_tree";
    case AssetKind::Sequence: return "sequence";
    case AssetKind::StringTable: return "string_table";
    case AssetKind::AnimController: return "anim_controller";
    case AssetKind::Dialogue: return "dialogue";
    case AssetKind::DataTable: return "data_table";
    case AssetKind::Curve: return "curve";
    case AssetKind::Groom: return "groom";
    case AssetKind::ProceduralGraph:
        return "procedural_graph";
    default: return "unknown";
    }
}

std::size_t CookedModel::triangle_count() const noexcept {
    std::size_t n = 0;
    for (const auto& m : meshes) n += m.data.triangle_count();
    return n;
}

ModelTriangles model_triangles(const CookedModel& model) {
    ModelTriangles out;
    // World transforms (parents always precede children).
    std::vector<math::Mat4> world(model.nodes.size(), math::Mat4::identity());
    for (std::size_t i = 0; i < model.nodes.size(); ++i) {
        const ModelNode& n = model.nodes[i];
        const math::Mat4 local = math::Mat4::trs(n.translation, n.rotation, n.scale);
        world[i] = n.parent >= 0 && std::size_t(n.parent) < i ? world[std::size_t(n.parent)] * local : local;
    }
    const auto add = [&](const ModelMesh& m, const math::Mat4* xf) {
        const auto base = std::uint32_t(out.positions.size());
        for (const render::Vertex3D& v : m.data.vertices) out.positions.push_back(xf ? xf->transform_point(v.position) : v.position);
        const std::size_t nv = m.data.vertices.size();
        const auto finite = [&](std::uint32_t k) {
            const math::Vec3 p = out.positions[base + k];
            return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
        };
        for (std::size_t t = 0; t + 2 < m.data.indices.size(); t += 3) {
            const std::uint32_t a = m.data.indices[t], b = m.data.indices[t + 1], c = m.data.indices[t + 2];
            if (a >= nv || b >= nv || c >= nv || a == b || b == c || a == c) continue;
            if (!finite(a) || !finite(b) || !finite(c)) continue;
            out.indices.insert(out.indices.end(), {base + a, base + b, base + c});
        }
    };
    std::vector<std::uint8_t> used(model.meshes.size(), 0);
    for (std::size_t i = 0; i < model.nodes.size(); ++i)
        for (const std::uint32_t mi : model.nodes[i].meshes) {
            if (mi >= model.meshes.size()) continue;
            used[mi] = 1;
            const bool skinned = model.nodes[i].skin >= 0 || !model.meshes[mi].data.skin.empty();
            add(model.meshes[mi], skinned ? nullptr : &world[i]);
        }
    for (std::size_t mi = 0; mi < model.meshes.size(); ++mi)
        if (!used[mi]) add(model.meshes[mi], nullptr);
    return out;
}

std::vector<std::uint8_t> serialize(const CookedHeader& header, const CookedTexture& texture) {
    BinaryWriter w;
    CookedHeader h = header;
    h.kind = AssetKind::Texture;
    write_header(w, h);
    write_texture_body(w, texture);
    return w.take();
}

std::vector<std::uint8_t> serialize(const CookedHeader& header, const CookedModel& model) {
    BinaryWriter w;
    CookedHeader h = header;
    h.kind = AssetKind::Model;
    write_header(w, h);
    w.u32(static_cast<std::uint32_t>(model.textures.size()));
    for (const auto& t : model.textures) write_texture_body(w, t);
    w.u32(static_cast<std::uint32_t>(model.materials.size()));
    for (const auto& m : model.materials) {
        w.str(m.name);
        write_color(w, m.base_color);
        write_color(w, m.emissive);
        w.f32(m.emissive_strength);
        w.f32(m.metallic);
        w.f32(m.roughness);
        w.f32(m.normal_scale);
        w.f32(m.alpha_cutoff);
        w.f32(m.occlusion_strength);
        w.f32(m.clearcoat);
        w.f32(m.clearcoat_roughness);
        for (float ch : m.sheen_color) w.f32(ch);
        w.f32(m.sheen_roughness);
        w.f32(m.anisotropy);
        w.f32(m.anisotropy_rotation);
        for (float ch : m.subsurface_color) w.f32(ch);
        w.f32(m.subsurface_thickness);
        w.u8(m.subsurface_skin ? 1 : 0);
        w.f32(m.subsurface_radius);
        w.u8(m.double_sided ? 1 : 0);
        w.u8(m.unlit ? 1 : 0);
        w.u8(static_cast<std::uint8_t>(m.blend));
        w.i32(m.base_color_texture);
        w.i32(m.metallic_roughness_texture);
        w.i32(m.normal_texture);
        w.i32(m.emissive_texture);
        for (std::int32_t t : m.wrinkles.normal) w.i32(t);
        for (std::int32_t t : m.wrinkles.color) w.i32(t);
        for (std::int32_t t : m.wrinkles.mask) w.i32(t);
        w.u32(static_cast<std::uint32_t>(m.wrinkles.regions.size()));
        for (const ModelWrinkleRegion& rg : m.wrinkles.regions) {
            w.str(rg.name);
            w.u8(rg.map);
            w.u8(rg.mask);
            w.u8(rg.channel);
            w.u32(static_cast<std::uint32_t>(rg.drivers.size()));
            for (const auto& [name, gain] : rg.drivers) {
                w.str(name);
                w.f32(gain);
            }
        }
    }
    w.u32(static_cast<std::uint32_t>(model.meshes.size()));
    for (const auto& m : model.meshes) {
        w.str(m.name);
        w.u32(m.material);
        w.array(m.data.vertices);
        w.array(m.data.indices);
        w.array(m.data.skin);
        w.u32(static_cast<std::uint32_t>(m.data.lods.size()));
        for (const auto& lod : m.data.lods) {
            w.f32(lod.error);
            w.array(lod.indices);
        }
        w.u32(static_cast<std::uint32_t>(m.data.morphs.size()));
        for (const auto& t : m.data.morphs) {
            w.str(t.name);
            w.array(t.vertices);
            w.array(t.positions);
            w.array(t.normals);
        }
        w.array(m.data.morph_weights);
        // Virtual geometry (version 18): its serialized form, empty when the mesh has none.
        w.array(m.data.virtual_geometry ? render::serialize_virtual_geometry(*m.data.virtual_geometry) : std::vector<std::uint8_t>{});
        // Run-time pose correctives (version 19, ADR-1378).
        w.i32(m.pose_network);
        w.array(m.pose_positions);
    }
    w.u32(static_cast<std::uint32_t>(model.nodes.size()));
    for (const auto& n : model.nodes) {
        w.str(n.name);
        w.i32(n.parent);
        w.pod(n.translation);
        w.pod(n.rotation);
        w.pod(n.scale);
        w.array(n.meshes);
        w.i32(n.skin);
        w.array(n.morph_weights);
        w.i32(n.light);
        w.i32(n.camera);
    }
    w.u32(static_cast<std::uint32_t>(model.skins.size()));
    for (const auto& skin : model.skins) {
        w.str(skin.name);
        w.array(skin.joints);
        w.array(skin.inverse_bind);
        w.u32(static_cast<std::uint32_t>(skin.correctives.size()));
        for (const ModelCorrective& c : skin.correctives) {
            w.str(c.morph);
            w.u32(c.joint);
            w.pod(c.axis);
            w.f32(c.start);
            w.f32(c.end);
            w.f32(c.release);
        }
    }
    w.u32(static_cast<std::uint32_t>(model.animations.size()));
    for (const auto& clip : model.animations) {
        w.str(clip.name);
        w.f32(clip.duration);
        w.u8(static_cast<std::uint8_t>(clip.loop));
        w.u32(static_cast<std::uint32_t>(clip.channels.size()));
        for (const auto& ch : clip.channels) {
            w.u32(ch.node);
            w.u8(static_cast<std::uint8_t>(ch.path));
            w.u8(static_cast<std::uint8_t>(ch.interpolation));
            w.u32(ch.width);
            w.array(ch.times);
            w.array(ch.values);
        }
    }
    w.u32(static_cast<std::uint32_t>(model.lights.size()));
    for (const auto& l : model.lights) {
        w.str(l.name);
        w.u8(static_cast<std::uint8_t>(l.type));
        w.pod(l.color);
        w.f32(l.intensity);
        w.f32(l.range);
        w.f32(l.inner_cone);
        w.f32(l.outer_cone);
    }
    w.u32(static_cast<std::uint32_t>(model.cameras.size()));
    for (const auto& c : model.cameras) {
        w.str(c.name);
        w.u8(c.orthographic ? 1 : 0);
        w.f32(c.yfov);
        w.f32(c.ymag);
        w.f32(c.aspect);
        w.f32(c.znear);
        w.f32(c.zfar);
    }
    w.u32(static_cast<std::uint32_t>(model.pose_networks.size()));
    for (const ModelPoseNetwork& p : model.pose_networks) {
        w.u32(p.skin);
        w.u32(p.positions);
        w.f32(p.scale);
        w.array(p.joints);
        w.array(p.row);
        w.array(p.col);
        w.array(p.weight);
        w.array(p.rest);
        w.array(p.unit_scale);
        w.array(p.unit_begin);
        w.array(p.unit_position);
        w.array(p.unit_offset);
        w.array(p.refined);
    }
    return w.take();
}

Status validate_model(const CookedModel& model) {
    const auto bad = [](std::string what) { return make_error(ErrorCode::InvalidArgument, std::move(what)); };
    for (std::size_t si = 0; si < model.skins.size(); ++si) {
        const ModelSkin& skin = model.skins[si];
        if (skin.joints.empty()) return bad(std::format("skin {} has no joints", si));
        if (skin.joints.size() > 65535) return bad(std::format("skin {} has too many joints", si));
        if (skin.inverse_bind.size() != skin.joints.size()) return bad(std::format("skin {} inverse bind count mismatch", si));
        for (const std::uint32_t j : skin.joints)
            if (j >= model.nodes.size()) return bad(std::format("skin {} joint node out of range", si));
        for (const ModelCorrective& c : skin.correctives) {
            if (c.joint >= skin.joints.size()) return bad(std::format("skin {} corrective '{}' joint out of range", si, c.morph));
            const bool release_ok = c.release == c.end || (c.end > c.start ? c.release > c.end : c.release < c.end);
            if (!(math::length(c.axis) > 0.5f) || !std::isfinite(c.start + c.end + c.release) || c.start == c.end || !release_ok)
                return bad(std::format("skin {} corrective '{}' has an invalid axis or range", si, c.morph));
        }
    }
    for (const ModelMaterial& mat : model.materials) {
        const ModelWrinkles& wr = mat.wrinkles;
        const auto tex_ok = [&](std::int32_t t) { return t >= -1 && t < static_cast<std::int32_t>(model.textures.size()); };
        for (const std::int32_t t : wr.normal) if (!tex_ok(t)) return bad(std::format("material '{}' wrinkle texture out of range", mat.name));
        for (const std::int32_t t : wr.color) if (!tex_ok(t)) return bad(std::format("material '{}' wrinkle texture out of range", mat.name));
        for (const std::int32_t t : wr.mask) if (!tex_ok(t)) return bad(std::format("material '{}' wrinkle texture out of range", mat.name));
        for (const ModelWrinkleRegion& rg : wr.regions) {
            if (rg.map > 2 || rg.mask > 3 || rg.channel > 3) return bad(std::format("material '{}' wrinkle region '{}' out of range", mat.name, rg.name));
            for (const auto& d : rg.drivers)
                if (!std::isfinite(d.second)) return bad(std::format("material '{}' wrinkle region '{}' has a non-finite gain", mat.name, rg.name));
        }
    }
    for (std::size_t k = 0; k < model.pose_networks.size(); ++k) {
        const ModelPoseNetwork& p = model.pose_networks[k];
        if (p.skin >= model.skins.size()) return bad(std::format("pose network {} skin out of range", k));
        if (const std::string e = validate_pose_network(p, model.skins[p.skin].joints.size()); !e.empty())
            return bad(std::format("pose network {}: {}", k, e));
    }
    for (const ModelMesh& mesh : model.meshes) {
        if (mesh.pose_network >= 0) {
            if (std::size_t(mesh.pose_network) >= model.pose_networks.size() || mesh.pose_positions.size() != mesh.data.vertices.size())
                return bad(std::format("mesh '{}' pose network reference", mesh.name));
            const std::size_t np = model.pose_networks[std::size_t(mesh.pose_network)].total_positions();
            for (const std::uint32_t q : mesh.pose_positions)
                if (q != ~0u && q >= np) return bad(std::format("mesh '{}' pose position out of range", mesh.name));
        } else if (mesh.pose_network != -1 || !mesh.pose_positions.empty()) {
            return bad(std::format("mesh '{}' pose network reference", mesh.name));
        }
        if (!mesh.data.skin.empty() && mesh.data.skin.size() != mesh.data.vertices.size())
            return bad(std::format("mesh '{}' skin stream size mismatch", mesh.name));
        if (const std::string e = render::validate_morphs(mesh.data); !e.empty()) return bad(std::format("mesh '{}': {}", mesh.name, e));
    }
    for (const ModelNode& node : model.nodes) {
        if (node.light < -1 || node.light >= static_cast<std::int32_t>(model.lights.size())) return bad("node light index out of range");
        if (node.camera < -1 || node.camera >= static_cast<std::int32_t>(model.cameras.size())) return bad("node camera index out of range");
        if (node.skin < -1 || node.skin >= static_cast<std::int32_t>(model.skins.size())) return bad("node skin index out of range");
        if (node.skin < 0) continue;
        const std::size_t joints = model.skins[static_cast<std::size_t>(node.skin)].joints.size();
        for (const std::uint32_t mi : node.meshes) {
            for (const render::SkinVertex& v : model.meshes[mi].data.skin)
                for (const std::uint16_t j : v.joints)
                    if (j >= joints) return bad(std::format("mesh '{}' joint index exceeds skin '{}'", model.meshes[mi].name, node.name));
        }
    }
    for (const auto& clip : model.animations)
        if (auto st = animation::validate(clip, model.nodes.size()); !st) return st;
    return {};
}

animation::AnimationSet make_animation_set(const CookedModel& model) {
    animation::AnimationSet set;
    set.nodes.reserve(model.nodes.size());
    for (const ModelNode& n : model.nodes)
        set.nodes.push_back({.name = n.name, .parent = n.parent, .rest = {n.translation, n.rotation, n.scale}});
    set.clips = model.animations;
    set.mesh_morphs.resize(model.meshes.size());
    for (std::size_t mi = 0; mi < model.meshes.size(); ++mi) {
        const render::MeshData& d = model.meshes[mi].data;
        auto& mm = set.mesh_morphs[mi];
        for (const auto& t : d.morphs) mm.names.push_back(t.name);
        mm.defaults = d.morph_weights;
        mm.defaults.resize(mm.names.size(), 0.0f);
    }
    // Nodes whose meshes have targets get weight nodes (their first such mesh names them; glTF
    // gives every primitive of a mesh the same targets).
    std::vector<animation::MorphNode> morphs;
    for (std::size_t ni = 0; ni < model.nodes.size(); ++ni)
        for (const std::uint32_t mi : model.nodes[ni].meshes)
            if (mi < set.mesh_morphs.size() && !set.mesh_morphs[mi].names.empty()) {
                animation::MorphNode mn{.node = static_cast<std::uint32_t>(ni), .names = set.mesh_morphs[mi].names,
                                        .defaults = set.mesh_morphs[mi].defaults};
                const auto& own = model.nodes[ni].morph_weights; // glTF node.weights override the mesh's
                for (std::size_t t = 0; t < own.size() && t < mn.defaults.size(); ++t) mn.defaults[t] = own[t];
                morphs.push_back(std::move(mn));
                break;
            }
    animation::expand_morph_weights(set, morphs);
    // Skeleton LOD (ADR-0221): fingers, toes, face, eyes, jaw, tongue, secondary chains and face
    // morph weights are detail; anything that also carries the body, an attachment, IK or a
    // mechanical part is not.
    constexpr std::uint32_t kDetail =
        kBoneFinger | kBoneToe | kBoneFace | kBoneEye | kBoneJaw | kBoneTongue | kBoneSecondary;
    constexpr std::uint32_t kKeep = kBoneSocket | kBoneIkTarget | kBoneIkPole | kBoneMechanical | kBoneSpine |
                                    kBoneHead | kBoneNeck | kBoneHand | kBoneArm | kBoneLeg | kBoneFoot | kBoneRoot;
    for (animation::AnimationSet::Node& n : set.nodes) {
        std::string_view name = n.name;
        if (n.is_morph())
            if (const std::size_t slash = name.rfind('/'); slash != std::string_view::npos)
                name.remove_prefix(slash + 1);
        const std::uint32_t roles = infer_bone_roles(name);
        n.lod = (roles & kDetail) && !(roles & kKeep) ? 1 : 0;
    }
    return set;
}

Result<CookedHeader> read_header(std::span<const std::uint8_t> bytes) {
    BinaryReader r(bytes);
    CookedHeader h;
    if (!parse_header(r, h)) return corrupt("header");
    if (h.version != kCookedFormatVersion)
        return make_error(ErrorCode::VersionMismatch, std::format("cooked format version {} (expected {})", h.version, kCookedFormatVersion));
    return h;
}

Result<CookedTexture> deserialize_texture(std::span<const std::uint8_t> bytes) {
    BinaryReader r(bytes);
    CookedHeader h;
    if (!parse_header(r, h)) return corrupt("header");
    if (h.version != kCookedFormatVersion) return make_error(ErrorCode::VersionMismatch, "cooked texture version");
    if (h.kind != AssetKind::Texture) return make_error(ErrorCode::InvalidArgument, "cooked asset is not a texture");
    CookedTexture t;
    if (!read_texture_body(r, t) || !r.at_end()) return corrupt("texture");
    return t;
}

Result<CookedTexture> deserialize_model_texture(std::span<const std::uint8_t> bytes, std::uint32_t index, const VariantFilter& keep) {
    BinaryReader r(bytes);
    CookedHeader h;
    if (!parse_header(r, h)) return corrupt("header");
    if (h.version != kCookedFormatVersion) return make_error(ErrorCode::VersionMismatch, "cooked model version");
    if (h.kind != AssetKind::Model) return make_error(ErrorCode::InvalidArgument, "cooked asset is not a model");
    std::uint32_t n = 0;
    if (!r.u32(n) || n > kMaxItems) return corrupt("texture count");
    if (index >= n) return make_error(ErrorCode::NotFound, "model has no texture " + std::to_string(index));
    // Textures come first in a cooked model: read up to the one wanted and stop.
    CookedTexture t;
    for (std::uint32_t i = 0; i < index; ++i)
        if (!skip_texture_body(r)) return corrupt("model texture");
    if (!read_texture_body(r, t, &keep)) return corrupt("model texture");
    return t;
}

Result<CookedTexture> deserialize_model_texture(std::span<const std::uint8_t> bytes, std::uint32_t index) {
    return deserialize_model_texture(bytes, index, VariantFilter{});
}

namespace {
Result<CookedModel> deserialize_model_impl(std::span<const std::uint8_t> bytes, bool skip_textures, bool skeleton_only,
                                           const VariantFilter* keep = nullptr) {
    BinaryReader r(bytes);
    CookedHeader h;
    if (!parse_header(r, h)) return corrupt("header");
    if (h.version != kCookedFormatVersion) return make_error(ErrorCode::VersionMismatch, "cooked model version");
    if (h.kind != AssetKind::Model) return make_error(ErrorCode::InvalidArgument, "cooked asset is not a model");
    CookedModel m;
    std::uint32_t n = 0;
    if (!r.u32(n) || n > kMaxItems) return corrupt("texture count");
    if (skip_textures) {
        for (std::uint32_t i = 0; i < n; ++i)
            if (!skip_texture_body(r)) return corrupt("model texture");
    } else {
        m.textures.resize(n);
        for (auto& t : m.textures)
            if (!read_texture_body(r, t, keep)) return corrupt("model texture");
    }
    const std::size_t texture_count = n;
    if (!r.u32(n) || n > kMaxItems) return corrupt("material count");
    m.materials.resize(n);
    for (auto& mat : m.materials) {
        std::uint8_t blend = 0;
        if (!r.str(mat.name) || !read_color(r, mat.base_color) || !read_color(r, mat.emissive) ||
            !r.f32(mat.emissive_strength) || !r.f32(mat.metallic) || !r.f32(mat.roughness) || !r.f32(mat.normal_scale) ||
            !r.f32(mat.alpha_cutoff) || !r.f32(mat.occlusion_strength) || !r.f32(mat.clearcoat) ||
            !r.f32(mat.clearcoat_roughness) || !r.f32(mat.sheen_color[0]) || !r.f32(mat.sheen_color[1]) ||
            !r.f32(mat.sheen_color[2]) || !r.f32(mat.sheen_roughness) || !r.f32(mat.anisotropy) || !r.f32(mat.anisotropy_rotation) || !r.f32(mat.subsurface_color[0]) ||
            !r.f32(mat.subsurface_color[1]) || !r.f32(mat.subsurface_color[2]) || !r.f32(mat.subsurface_thickness) || !r.boolean(mat.subsurface_skin) || !r.f32(mat.subsurface_radius) || !r.boolean(mat.double_sided) || !r.boolean(mat.unlit) ||
            !r.u8(blend) || blend > static_cast<std::uint8_t>(MaterialBlendMode::Additive) ||
            !r.i32(mat.base_color_texture) || !r.i32(mat.metallic_roughness_texture) || !r.i32(mat.normal_texture) ||
            !r.i32(mat.emissive_texture))
            return corrupt("material");
        mat.blend = static_cast<MaterialBlendMode>(blend);
        for (const std::int32_t ti : {mat.base_color_texture, mat.metallic_roughness_texture, mat.normal_texture, mat.emissive_texture})
            if (ti < -1 || ti >= static_cast<std::int32_t>(texture_count)) return corrupt("material texture index");
        ModelWrinkles& wr = mat.wrinkles;
        for (std::int32_t& t : wr.normal) if (!r.i32(t)) return corrupt("material wrinkles");
        for (std::int32_t& t : wr.color) if (!r.i32(t)) return corrupt("material wrinkles");
        for (std::int32_t& t : wr.mask) if (!r.i32(t)) return corrupt("material wrinkles");
        std::uint32_t regions = 0;
        if (!r.u32(regions) || regions > 64) return corrupt("material wrinkle regions");
        wr.regions.resize(regions);
        for (ModelWrinkleRegion& rg : wr.regions) {
            std::uint32_t drivers = 0;
            if (!r.str(rg.name) || !r.u8(rg.map) || !r.u8(rg.mask) || !r.u8(rg.channel) || !r.u32(drivers) || drivers > 256)
                return corrupt("material wrinkle region");
            rg.drivers.resize(drivers);
            for (auto& [name, gain] : rg.drivers)
                if (!r.str(name) || !r.f32(gain)) return corrupt("material wrinkle driver");
        }
        for (const std::int32_t ti : wr.normal) if (ti < -1 || ti >= static_cast<std::int32_t>(texture_count)) return corrupt("wrinkle texture index");
        for (const std::int32_t ti : wr.color) if (ti < -1 || ti >= static_cast<std::int32_t>(texture_count)) return corrupt("wrinkle texture index");
        for (const std::int32_t ti : wr.mask) if (ti < -1 || ti >= static_cast<std::int32_t>(texture_count)) return corrupt("wrinkle texture index");
    }
    if (!r.u32(n) || n > kMaxItems) return corrupt("mesh count");
    m.meshes.resize(n);
    for (auto& mesh : m.meshes) {
        if (skeleton_only) {
            using V = decltype(mesh.data.vertices)::value_type;
            using I = decltype(mesh.data.indices)::value_type;
            using S = decltype(mesh.data.skin)::value_type;
            if (!r.str(mesh.name) || !r.u32(mesh.material) || !r.skip_array<V>() || !r.skip_array<I>() || !r.skip_array<S>())
                return corrupt("mesh");
            if (mesh.material >= m.materials.size()) return corrupt("mesh material index");
            std::uint32_t lods = 0;
            if (!r.u32(lods) || lods >= render::kMaxMeshLods) return corrupt("mesh lod count");
            for (std::uint32_t l = 0; l < lods; ++l) {
                float error = 0;
                if (!r.f32(error) || !r.skip_array<I>()) return corrupt("mesh lod");
            }
            std::uint32_t morphs = 0;
            if (!r.u32(morphs) || morphs > render::kMaxMorphTargets) return corrupt("mesh morph count");
            mesh.data.morphs.resize(morphs);
            for (auto& t : mesh.data.morphs) {
                using MV = decltype(t.vertices)::value_type;
                using MP = decltype(t.positions)::value_type;
                using MN = decltype(t.normals)::value_type;
                if (!r.str(t.name) || !r.skip_array<MV>(kMaxItems * 64) || !r.skip_array<MP>(kMaxItems * 64) ||
                    !r.skip_array<MN>(kMaxItems * 64))
                    return corrupt("mesh morph target");
            }
            if (!r.array(mesh.data.morph_weights, render::kMaxMorphTargets)) return corrupt("mesh morph weights");
            if (!r.skip_array<std::uint8_t>(kMaxItems * 1024)) return corrupt("mesh virtual geometry");
            if (!r.i32(mesh.pose_network) || !r.skip_array<std::uint32_t>()) return corrupt("mesh pose network");
            mesh.pose_network = -1;
            continue;
        }
        if (!r.str(mesh.name) || !r.u32(mesh.material) || !r.array(mesh.data.vertices) || !r.array(mesh.data.indices) ||
            !r.array(mesh.data.skin))
            return corrupt("mesh");
        if (mesh.material >= m.materials.size()) return corrupt("mesh material index");
        for (const std::uint32_t i : mesh.data.indices)
            if (i >= mesh.data.vertices.size()) return corrupt("mesh index out of range");
        std::uint32_t lods = 0;
        if (!r.u32(lods) || lods >= render::kMaxMeshLods) return corrupt("mesh lod count");
        mesh.data.lods.resize(lods);
        for (auto& lod : mesh.data.lods) {
            if (!r.f32(lod.error) || !std::isfinite(lod.error) || lod.error < 0 || !r.array(lod.indices) ||
                lod.indices.size() % 3 != 0)
                return corrupt("mesh lod");
            for (const std::uint32_t i : lod.indices)
                if (i >= mesh.data.vertices.size()) return corrupt("mesh lod index out of range");
        }
        std::uint32_t morphs = 0;
        if (!r.u32(morphs) || morphs > render::kMaxMorphTargets) return corrupt("mesh morph count");
        mesh.data.morphs.resize(morphs);
        for (auto& t : mesh.data.morphs)
            if (!r.str(t.name) || !r.array(t.vertices, kMaxItems * 64) || !r.array(t.positions, kMaxItems * 64) ||
                !r.array(t.normals, kMaxItems * 64))
                return corrupt("mesh morph target");
        if (!r.array(mesh.data.morph_weights, render::kMaxMorphTargets)) return corrupt("mesh morph weights");
        if (const std::string e = render::validate_morphs(mesh.data); !e.empty()) return corrupt(std::format("mesh '{}': {}", mesh.name, e));
        std::vector<std::uint8_t> vg_bytes;
        if (!r.array(vg_bytes, kMaxItems * 1024)) return corrupt("mesh virtual geometry");
        if (!vg_bytes.empty()) {
            auto vg = render::deserialize_virtual_geometry(vg_bytes);
            if (!vg || vg->vertex_count != mesh.data.vertices.size())
                return corrupt(std::format("mesh '{}': virtual geometry", mesh.name));
            mesh.data.virtual_geometry = std::make_shared<const render::VirtualGeometry>(std::move(vg).value());
        }
        if (!r.i32(mesh.pose_network) || !r.array(mesh.pose_positions)) return corrupt("mesh pose network");
    }
    if (!r.u32(n) || n > kMaxItems) return corrupt("node count");
    m.nodes.resize(n);
    for (std::size_t i = 0; i < m.nodes.size(); ++i) {
        auto& node = m.nodes[i];
        if (!r.str(node.name) || !r.i32(node.parent) || !r.pod(node.translation) || !r.pod(node.rotation) ||
            !r.pod(node.scale) || !r.array(node.meshes) || !r.i32(node.skin) ||
            !r.array(node.morph_weights, render::kMaxMorphTargets) || !r.i32(node.light) || !r.i32(node.camera))
            return corrupt("node");
        if (node.parent < -1 || node.parent >= static_cast<std::int32_t>(i)) return corrupt("node parent order");
        for (const std::uint32_t mi : node.meshes)
            if (mi >= m.meshes.size()) return corrupt("node mesh index");
    }
    if (!r.u32(n) || n > kMaxItems) return corrupt("skin count");
    m.skins.resize(n);
    for (auto& skin : m.skins) {
        if (!r.str(skin.name) || !r.array(skin.joints, kMaxItems) || !r.array(skin.inverse_bind, kMaxItems)) return corrupt("skin");
        std::uint32_t nc = 0;
        if (!r.u32(nc) || nc > render::kMaxMorphTargets) return corrupt("skin correctives");
        skin.correctives.resize(nc);
        for (ModelCorrective& c : skin.correctives)
            if (!r.str(c.morph) || !r.u32(c.joint) || !r.pod(c.axis) || !r.f32(c.start) || !r.f32(c.end) || !r.f32(c.release)) return corrupt("skin corrective");
    }
    if (!r.u32(n) || n > kMaxItems) return corrupt("animation count");
    m.animations.resize(n);
    for (auto& clip : m.animations) {
        std::uint32_t channels = 0;
        std::uint8_t loop = 0;
        if (!r.str(clip.name) || !r.f32(clip.duration) || !r.u8(loop) || loop > 3 || !r.u32(channels) || channels > kMaxItems)
            return corrupt("animation");
        clip.loop = static_cast<animation::ClipLoop>(loop);
        clip.channels.resize(channels);
        for (auto& ch : clip.channels) {
            std::uint8_t path = 0, interp = 0;
            if (!r.u32(ch.node) || !r.u8(path) || !r.u8(interp) || path > 3 || interp > 2 || !r.u32(ch.width) ||
                !r.array(ch.times) || !r.array(ch.values))
                return corrupt("animation channel");
            ch.path = static_cast<animation::Path>(path);
            ch.interpolation = static_cast<animation::Interpolation>(interp);
        }
    }
    if (!r.u32(n) || n > kMaxItems) return corrupt("light count");
    m.lights.resize(n);
    for (auto& l : m.lights) {
        std::uint8_t type = 0;
        if (!r.str(l.name) || !r.u8(type) || type > 2 || !r.pod(l.color) || !r.f32(l.intensity) || !r.f32(l.range) ||
            !r.f32(l.inner_cone) || !r.f32(l.outer_cone))
            return corrupt("light");
        l.type = static_cast<ModelLight::Type>(type);
    }
    if (!r.u32(n) || n > kMaxItems) return corrupt("camera count");
    m.cameras.resize(n);
    for (auto& c : m.cameras) {
        std::uint8_t ortho = 0;
        if (!r.str(c.name) || !r.u8(ortho) || ortho > 1 || !r.f32(c.yfov) || !r.f32(c.ymag) || !r.f32(c.aspect) ||
            !r.f32(c.znear) || !r.f32(c.zfar))
            return corrupt("camera");
        c.orthographic = ortho != 0;
    }
    if (!r.u32(n) || n > 64) return corrupt("pose network count");
    m.pose_networks.resize(n);
    for (ModelPoseNetwork& p : m.pose_networks)
        if (!r.u32(p.skin) || !r.u32(p.positions) || !r.f32(p.scale) || !r.array(p.joints, 65535) || !r.array(p.row) ||
            !r.array(p.col) || !r.array(p.weight) || !r.array(p.rest, 65536) || !r.array(p.unit_scale, 65536) ||
            !r.array(p.unit_begin, 65537) || !r.array(p.unit_position) || !r.array(p.unit_offset) || !r.array(p.refined))
            return corrupt("pose network");
    if (skeleton_only) m.pose_networks.clear(); // its meshes were skipped
    if (!r.at_end()) return corrupt("trailing bytes");
    if (skip_textures && !skeleton_only) {
        // validate_model also checks material texture indices, which were checked above against
        // the skipped texture count.
        for (auto& mat : m.materials) {
            mat.base_color_texture = mat.metallic_roughness_texture = mat.normal_texture = mat.emissive_texture = -1;
            mat.wrinkles = {};
        }
    }
    if (skeleton_only) {
        // validate_model checks skin streams against mesh geometry, which was skipped; check the
        // parts the animation system uses.
        for (const auto& skin : m.skins)
            for (const std::uint32_t j : skin.joints)
                if (j >= m.nodes.size()) return corrupt("skin joint index");
        for (const auto& clip : m.animations)
            if (auto st = animation::validate(clip, m.nodes.size()); !st) return corrupt(st.error().message);
        return m;
    }
    if (auto st = validate_model(m); !st) return corrupt(st.error().message);
    return m;
}
} // namespace

Result<CookedModel> deserialize_model(std::span<const std::uint8_t> bytes) { return deserialize_model_impl(bytes, false, false); }

Result<CookedModel> deserialize_model(std::span<const std::uint8_t> bytes, const VariantFilter& keep) {
    return deserialize_model_impl(bytes, false, false, &keep);
}

Result<CookedModel> deserialize_model_skeleton(std::span<const std::uint8_t> bytes) { return deserialize_model_impl(bytes, true, true); }

Result<std::vector<std::uint8_t>> make_skeleton_sidecar(std::span<const std::uint8_t> model_bytes) {
    auto header = read_header(model_bytes);
    if (!header) return std::move(header).error();
    auto m = deserialize_model_skeleton(model_bytes);
    if (!m) return std::move(m).error();
    for (auto& mat : m->materials) {
        mat.base_color_texture = mat.metallic_roughness_texture = mat.normal_texture = mat.emissive_texture = -1;
        mat.wrinkles = {};
    }
    return serialize(*header, *m);
}

Result<CookedModel> deserialize_model_geometry(std::span<const std::uint8_t> bytes) { return deserialize_model_impl(bytes, true, false); }

render::ImageF CookedTexture::hdr_image() const {
    render::ImageF img;
    if (!hdr) return img;
    img.width = hdr_width;
    img.height = hdr_height;
    img.pixels.resize(hdr_pixels.size());
    for (std::size_t i = 0; i < hdr_pixels.size(); ++i) img.pixels[i] = render::half_to_float(hdr_pixels[i]);
    return img;
}

bool CookedTexture::has_rgba8() const noexcept {
    for (const auto& m : mips)
        if (m.pixels.empty()) return false;
    return true;
}

Result<render::Image> rgba8_level(const CookedTexture& t, std::size_t level) {
    if (level >= t.mips.size()) return make_error(ErrorCode::InvalidArgument, std::format("{}: mip {} out of range", t.name, level));
    const render::Image& m = t.mips[level];
    if (!m.pixels.empty()) return m;
    for (const auto& v : t.compressed) {
        if (v.levels.size() != t.mips.size()) continue;
        auto img = decode_texture(v.levels[level], m.width, m.height, v.codec, t.srgb);
        if (img) return img;
    }
    return make_error(ErrorCode::ParseError, std::format("{}: mip {} has no RGBA8 pixels and no decodable variant", t.name, level));
}

} // namespace gamut::assets
