// SPDX-License-Identifier: Apache-2.0
#include "groom_rendering.hpp"
#include "gamut/groom/fit.hpp"
#include "gamut/runtime/groom_access.hpp"

#include "gamut/animation/animation.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/core/log.hpp"
#include "gamut/render/scene_renderer.hpp"
#include "gamut/render/strands.hpp"
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/scene/scene.hpp"

#include <algorithm>
#include <optional>
#include <cctype>
#include <cmath>
#include <cstring>
#include <format>

namespace gamut::runtime {

using namespace math;

namespace {
// Eyelashes and brows are short and stiff: they follow the head exactly, which also saves their
// simulation cost (ADR-0370).
bool kinematic_region(groom::Region r) noexcept {
    return r == groom::Region::Eyelashes || r == groom::Region::Eyebrows;
}
// Bitwise equal point lists (ADR-1500): equal guides give bitwise equal strands.
bool same_points(const std::vector<Vec3>& a, std::span<const Vec3> b) noexcept {
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(Vec3)) == 0);
}

std::uint64_t mix(std::uint64_t h, std::uint64_t v) noexcept {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}
std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// The node named `joint` (case-insensitive; else the first whose name contains it), or -1.
std::int32_t find_node(const assets::CookedModel& model, std::string_view joint) {
    const std::string want = lower(joint);
    if (want.empty()) return -1;
    for (std::size_t i = 0; i < model.nodes.size(); ++i)
        if (lower(model.nodes[i].name) == want) return static_cast<std::int32_t>(i);
    for (std::size_t i = 0; i < model.nodes.size(); ++i)
        if (lower(model.nodes[i].name).find(want) != std::string::npos) return static_cast<std::int32_t>(i);
    return -1;
}

// The bind-pose centres of the skin's two eye joints (ADR-1506): joints named like "eye" but not
// a lid, brow, lash, end or aim joint, in the mesh's space. Needs exactly one on each side.
std::optional<groom::Eyes> find_eyes(const assets::CookedModel& model, const assets::ModelSkin& skin) {
    std::vector<Vec3> found;
    for (std::size_t j = 0; j < skin.joints.size() && j < skin.inverse_bind.size(); ++j) {
        if (skin.joints[j] >= model.nodes.size()) continue;
        const std::string n = lower(model.nodes[skin.joints[j]].name);
        if (n.find("eye") == std::string::npos) continue;
        bool skip = false;
        for (const char* not_eye : {"lid", "brow", "lash", "end", "aim", "target", "look", "socket"})
            skip = skip || n.find(not_eye) != std::string::npos;
        if (skip) continue;
        found.push_back(inverse(skin.inverse_bind[j]).transform_point({0, 0, 0}));
    }
    if (found.size() != 2) return std::nullopt;
    const float d = length(found[0] - found[1]);
    if (!(d > 1e-4f) || !std::isfinite(d)) return std::nullopt;
    return groom::Eyes{found[0], found[1]};
}

// Body colliders for long hair (ADR-0981): one capsule per skin joint outside the hair's own
// joint tree whose vertices are within reach of the groom (neck, chest, shoulders, upper arms),
// fitted to the vertices that joint dominates in the bind pose: principal axis, and the median
// distance from it as the radius so the capsule stays inside the skin. Capsules that would hold a
// guide root are shrunk below it, so hair never starts inside a collider.
void fit_body_capsules(const render::MeshData& md, const std::vector<char>& in_tree, const groom::Groom& groom,
                       const groom::Sphere& head, std::vector<GroomBodyCapsule>& out) {
    out.clear();
    if (md.skin.size() != md.vertices.size() || in_tree.empty()) return;
    float reach = head.radius;
    for (const groom::Layer& l : groom.layers)
        for (const groom::Guide& g : l.guides)
            for (const Vec3 p : g.points) reach = std::max(reach, length(p - head.centre));
    reach += head.radius * 0.5f;
    std::vector<std::vector<Vec3>> clouds(in_tree.size());
    for (std::size_t v = 0; v < md.vertices.size(); ++v) {
        const render::SkinVertex& sv = md.skin[v];
        int best = 0;
        for (int k = 1; k < 4; ++k)
            if (sv.weights[k] > sv.weights[best]) best = k;
        const std::uint16_t j = sv.joints[best];
        if (sv.weights[best] < 0.5f || j >= in_tree.size() || in_tree[j]) continue;
        clouds[j].push_back(md.vertices[v].position);
    }
    struct Fit {
        GroomBodyCapsule c;
        float dist;
    };
    std::vector<Fit> fits;
    for (std::size_t j = 0; j < clouds.size(); ++j) {
        const auto& pts = clouds[j];
        if (pts.size() < 24) continue;
        bool near = false;
        for (const Vec3 p : pts) near = near || length(p - head.centre) < reach;
        if (!near) continue;
        Vec3 mean{};
        for (const Vec3 p : pts) mean = mean + p;
        mean = mean * (1.0f / static_cast<float>(pts.size()));
        float cov[3][3]{};
        for (const Vec3 p : pts) {
            const Vec3 d = p - mean;
            const float a[3] = {d.x, d.y, d.z};
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c) cov[r][c] += a[r] * a[c];
        }
        Vec3 axis{0.577f, 0.577f, 0.577f};
        for (int it = 0; it < 24; ++it) {
            const Vec3 n{cov[0][0] * axis.x + cov[0][1] * axis.y + cov[0][2] * axis.z,
                         cov[1][0] * axis.x + cov[1][1] * axis.y + cov[1][2] * axis.z,
                         cov[2][0] * axis.x + cov[2][1] * axis.y + cov[2][2] * axis.z};
            const float l = length(n);
            if (!(l > 1e-12f)) break;
            axis = n * (1.0f / l);
        }
        float t0 = 1e30f, t1 = -1e30f;
        std::vector<float> radial;
        radial.reserve(pts.size());
        for (const Vec3 p : pts) {
            const float t = dot(p - mean, axis);
            t0 = std::min(t0, t);
            t1 = std::max(t1, t);
            radial.push_back(length(p - mean - axis * t));
        }
        std::nth_element(radial.begin(), radial.begin() + static_cast<std::ptrdiff_t>(radial.size() / 2), radial.end());
        float r = radial[radial.size() / 2];
        if (!(r > 1e-4f)) continue;
        const float half = std::max((t1 - t0) * 0.5f - r * 0.5f, 0.0f), mid = (t0 + t1) * 0.5f;
        GroomBodyCapsule c{static_cast<std::uint32_t>(j), mean + axis * (mid - half), mean + axis * (mid + half), r};
        // Keep every guide root (and its first segment) outside.
        for (const groom::Layer& l : groom.layers)
            for (const groom::Guide& g : l.guides) {
                const Vec3 ab = c.b - c.a;
                const float ab2 = dot(ab, ab);
                const float t = ab2 > 0 ? std::clamp(dot(g.root - c.a, ab) / ab2, 0.0f, 1.0f) : 0.0f;
                c.radius = std::min(c.radius, length(g.root - (c.a + ab * t)) * 0.9f - 0.002f);
            }
        if (c.radius < 0.01f) continue;
        fits.push_back({c, length((c.a + c.b) * 0.5f - head.centre)});
    }
    std::sort(fits.begin(), fits.end(), [](const Fit& a, const Fit& b) { return a.dist < b.dist; });
    for (std::size_t i = 0; i < fits.size() && i < 8; ++i) out.push_back(fits[i].c);
}

bool descends_from(const assets::CookedModel& model, std::uint32_t node, std::int32_t ancestor) {
    for (std::int32_t n = static_cast<std::int32_t>(node); n >= 0 && static_cast<std::size_t>(n) < model.nodes.size();
         n = model.nodes[static_cast<std::size_t>(n)].parent)
        if (n == ancestor) return true;
    return false;
}

// ADR-2306: the head a fitted groom was authored on, selected like the target: the triangles of
// mesh `mesh_index` in `model` skinned to `bind_joint` and its children (all of them when the
// mesh has no skin).
Result<groom::Surface> source_head_surface(assets::AssetDatabase& db, const Uuid& model, std::uint32_t mesh_index,
                                           std::string_view bind_joint, float bind_weight) {
    auto geo = db.load_model_geometry(model);
    if (!geo) return geo.error();
    if (mesh_index >= geo->meshes.size()) return make_error(ErrorCode::InvalidArgument, "source_head_mesh out of range");
    const render::MeshData& md = geo->meshes[mesh_index].data;
    std::vector<Vec3> positions(md.vertices.size()), normals(md.vertices.size());
    for (std::size_t v = 0; v < md.vertices.size(); ++v) {
        positions[v] = md.vertices[v].position;
        normals[v] = md.vertices[v].normal;
    }
    std::int32_t skin_index = -1;
    for (const assets::ModelNode& n : geo->nodes)
        if (n.skin >= 0 && std::find(n.meshes.begin(), n.meshes.end(), mesh_index) != n.meshes.end()) skin_index = n.skin;
    std::vector<float> weight;
    if (md.skinned() && skin_index >= 0 && static_cast<std::size_t>(skin_index) < geo->skins.size()) {
        const std::int32_t node = find_node(*geo, bind_joint);
        if (node < 0) return make_error(ErrorCode::NotFound, std::format("no joint named '{}' in the source head", bind_joint));
        const assets::ModelSkin& skin = geo->skins[static_cast<std::size_t>(skin_index)];
        std::vector<char> in_tree(skin.joints.size(), 0);
        for (std::size_t j = 0; j < skin.joints.size(); ++j) in_tree[j] = descends_from(*geo, skin.joints[j], node) ? 1 : 0;
        weight.assign(md.vertices.size(), 0.0f);
        for (std::size_t v = 0; v < md.skin.size(); ++v)
            for (int k = 0; k < 4; ++k) {
                const std::uint16_t j = md.skin[v].joints[k];
                if (j < in_tree.size() && in_tree[j]) weight[v] += md.skin[v].weights[k];
            }
    }
    auto sel = groom::select_surface(positions, normals, md.indices, weight, std::clamp(bind_weight, 0.0f, 1.0f));
    if (!sel) return sel.error();
    return std::move(sel->surface);
}

} // namespace

const render::GpuMesh* GroomCache::chunk_mesh(render::GpuContext& ctx, std::uint32_t points, std::uint32_t subdivisions) {
    subdivisions = std::clamp(subdivisions, 1u, render::kMaxStrandSubdivisions);
    const std::uint32_t key = points | subdivisions << 16;
    if (auto it = chunk_meshes_.find(key); it != chunk_meshes_.end()) return &it->second;
    auto mesh = ctx.create_mesh(render::make_strand_chunk_mesh(points, subdivisions), "groom_strand_chunk");
    if (!mesh) {
        GAMUT_LOG_ERROR("runtime", "groom strand chunk mesh: {}", mesh.error().message);
        return nullptr;
    }
    return &chunk_meshes_.emplace(key, *mesh).first->second;
}

GroomCache::GpuStrands::~GpuStrands() {
    if (!device) return;
    if (records) device->destroy(records);
    if (output) device->destroy(output);
}

GroomCache::GpuCards::~GpuCards() {
    if (!ctx) return;
    ctx->destroy(mesh);
    if (texture) ctx->device().destroy(texture);
}

bool GroomCache::draw_cards(render::GpuContext& ctx, render::SceneRenderer& renderer, LayerState& ls, const groom::Layer& layer,
                            std::span<const Vec3> guides, Quat head, const groom::GroomComponent& c, std::uint64_t motion) {
    if (!ls.cards_tried) {
        ls.cards_tried = true;
        auto made = groom::make_cards(layer);
        if (!made || made->mesh.cards() == 0) {
            if (!made) GAMUT_LOG_WARN("groom", "hair cards for layer '{}': {}", layer.name, made.error().message);
            return false;
        }
        auto gc = std::make_unique<GpuCards>();
        gc->ctx = &ctx;
        // ADR-2496: a coverage-preserving mip chain, so the alpha-tested cards keep their hair at a distance.
        std::vector<render::Image> chain;
        std::uint32_t side = made->atlas.size;
        for (auto& level : groom::card_albedo_mips(made->atlas, 0.5f)) {
            render::Image img;
            img.width = img.height = side;
            img.pixels = std::move(level);
            chain.push_back(std::move(img));
            side = std::max(1u, side / 2);
        }
        auto tex = ctx.create_texture_mips(chain, {.srgb = true, .name = "groom_card_atlas"});
        if (!tex) {
            GAMUT_LOG_WARN("groom", "hair card atlas: {}", tex.error().message);
            return false;
        }
        gc->texture = *tex;
        const groom::CardMesh& cm = made->mesh;
        gc->data.vertices.resize(cm.positions.size());
        for (std::size_t v = 0; v < cm.positions.size(); ++v) {
            render::Vertex3D& vx = gc->data.vertices[v];
            vx.uv = {cm.uvs[v][0], cm.uvs[v][1]};
            vx.tangent = cm.tangents[v];
            const Vec3 col = v < cm.colors.size() ? cm.colors[v] : Vec3{1, 1, 1};
            vx.color = render::pack_vertex_color({col.x, col.y, col.z, 1.0f});
        }
        gc->data.indices = cm.indices;
        ls.cards = std::make_unique<groom::HairCards>(std::move(*made));
        ls.gpu_cards = std::move(gc);
    }
    if (!ls.cards || !ls.gpu_cards) return false;
    GpuCards& gc = *ls.gpu_cards;
    const groom::CardMesh& cm = ls.cards->mesh;
    groom::deform_cards(layer, cm, guides, head, gc.positions, gc.normals);
    for (std::size_t v = 0; v < gc.data.vertices.size() && v < gc.positions.size(); ++v) {
        render::Vertex3D& vx = gc.data.vertices[v];
        vx.position = gc.positions[v];
        vx.normal = gc.normals[v];
    }
    const bool had = static_cast<bool>(gc.mesh.vertices);
    if (Status st = had ? ctx.update_mesh(gc.mesh, gc.data, "groom_cards") : Status{}; !st) return false;
    if (!had) {
        auto m = ctx.create_mesh(gc.data, "groom_cards");
        if (!m) return false;
        gc.mesh = std::move(*m);
    }
    render::Material m;
    m.base_color = {1, 1, 1, 1};
    m.base_color_texture = gc.texture;
    m.alpha_cutoff = 0.5f;
    m.double_sided = true;
    m.roughness = std::clamp(c.roughness, 0.05f, 1.0f);
    m.anisotropy = 0.8f; // highlights stretched along the strands
    renderer.submit(gc.mesh, m, Mat4::identity(), motion);
    return true;
}

bool GroomCache::build_gpu(render::GpuContext& ctx, LayerState& ls, const groom::Layer& layer) {
    const groom::Style& st = layer.style;
    const auto strands = static_cast<std::uint32_t>(layer.strands.size());
    // ADR-2307: authored strands (ADR-2304) have their own point count and compute shader.
    const bool authored = !layer.authored.empty();
    const std::uint32_t full_points = authored ? layer.authored.points_per_strand : groom::strand_segments(st) + 1;
    const std::uint32_t points = std::clamp(full_points, render::kMinStrandPoints, render::kMaxStrandPoints);
    if (strands == 0 || full_points > render::kMaxStrandPoints) return false;
    if (authored && groom::gpu_deform_params(layer, {}).authored_points == 0) return false;
    auto g = std::make_unique<GpuStrands>();
    rhi::Device& dev = ctx.device();
    g->device = &dev;
    const std::uint32_t chunks = render::strand_chunks(strands);
    g->region = chunks * render::strand_chunk_matrices(points);
    std::vector<Vec4> records;
    if (authored)
        groom::pack_gpu_authored(layer, records);
    else
        groom::pack_gpu_strands(layer, records);
    const std::size_t record_bytes = records.size() * sizeof(Vec4);
    const std::size_t out_bytes = std::size_t{g->region} * 2 * sizeof(Mat4);
    if (record_bytes > std::numeric_limits<std::uint32_t>::max() || out_bytes > std::numeric_limits<std::uint32_t>::max()) return false;
    auto rb = dev.create_buffer({"groom_strand_records", static_cast<std::uint32_t>(record_bytes), rhi::BufferUsageComputeRead});
    if (!rb) return false;
    g->records = *rb;
    auto ob = dev.create_buffer({"groom_strand_palette", static_cast<std::uint32_t>(out_bytes),
                                 rhi::BufferUsageStorageWrite | rhi::BufferUsageStorageRead});
    if (!ob) return false; // ~GpuStrands releases the records
    g->output = *ob;
    auto cmd = dev.begin_commands();
    cmd.upload_buffer(g->records, 0, {reinterpret_cast<const std::uint8_t*>(records.data()), record_bytes});
    cmd.submit();
    // Draw bounds: a strand point is a blend of its guides at one parameter, moved by its
    // root-frame offset (any direction), the curl radius and the frizz (three axes).
    const float spread = authored ? 0.0f : std::max(st.curl_radius, 0.0f) + std::max(st.frizz, 0.0f) * groom::kFrizzFlyaway * st.length * 1.7321f;
    // Authored strands: a point lies within its strand's reach of its guides (a little more
    // between knots, where the rotations blend).
    std::vector<float> reach;
    if (authored) groom::authored_gpu_reach(layer, reach);
    g->chunk_guides.resize(chunks);
    g->chunk_pad.assign(chunks, 0.0f);
    for (std::uint32_t k = 0; k < chunks; ++k) {
        auto& used = g->chunk_guides[k];
        const std::uint32_t last = std::min(strands, (k + 1) * render::kStrandChunkStrands);
        for (std::uint32_t i = k * render::kStrandChunkStrands; i < last; ++i) {
            const groom::Strand& sd = layer.strands[i];
            used.insert(used.end(), {sd.guides[0], sd.guides[1], sd.guides[2], sd.clump});
            // Clump-tier strands (ADR-1924) are card wide: their own width scale counts too.
            const float off = authored && i < reach.size() ? reach[i] * 1.1f + 0.002f : length(sd.offset);
            g->chunk_pad[k] = std::max(g->chunk_pad[k], off + spread + sd.width * std::max(st.root_width, st.tip_width));
        }
        std::sort(used.begin(), used.end());
        used.erase(std::unique(used.begin(), used.end()), used.end());
    }
    ls.gpu = std::move(g);
    return true;
}

namespace {
// Whether `box` can show in the frustum or shadow it (ADR-0996). The shadow test sweeps the box
// along the sun direction: it is out only if both ends of the sweep are behind the same plane
// of the frustum truncated at the sun's shadow distance (the half-space is convex, so the whole
// sweep is then behind it). Hair behind the camera that shadows the view is kept.
bool box_outside(const math::Frustum& f, Vec3 c, Vec3 e, Vec3 sweep) noexcept {
    for (const auto& p : f.planes) {
        const float r = e.x * std::fabs(p.x) + e.y * std::fabs(p.y) + e.z * std::fabs(p.z);
        const float d0 = p.x * c.x + p.y * c.y + p.z * c.z + p.w;
        const float d1 = d0 + p.x * sweep.x + p.y * sweep.y + p.z * sweep.z;
        if (d0 < -r && d1 < -r) return true;
    }
    return false;
}
} // namespace

void GroomCache::clear(render::GpuContext& ctx) {
    for (auto& [points, mesh] : chunk_meshes_) ctx.destroy(mesh);
    chunk_meshes_.clear();
    instances_.clear();
}

void GroomCache::extract(scene::Scene& scene, GpuAssetCache& assets, render::SceneRenderer& renderer,
                         const render::Camera3D& camera, std::uint32_t render_height, jobs::JobSystem* jobs,
                         ExtractStats& stats, const render::DirectionalLight* sun, const render::Environment* env) {
    ++calls_;
    render::GpuContext& ctx = assets.context();
    auto& w = scene.world();
    const render::SurfaceVertexStage* stage = nullptr;
    bool stage_checked = false;
    const float height = static_cast<float>(render_height ? render_height : 720u);
    const float pixel = 2.0f * std::tan(std::max(camera.fov_y, 1e-3f) * 0.5f) / height;
    // Quality tiers (ADR-0371): hair_detail scales the size LOD is picked from; without TAA the
    // coverage dither would show as noise, so strands draw solid at their widened width.
    const render::RenderSettings& rs = renderer.settings();
    const float detail = std::isfinite(rs.hair_detail) ? std::clamp(rs.hair_detail, 0.1f, 4.0f) : 1.0f;
    const float coverage_floor = rs.taa || renderer.stats().taa ? 0.0f : 1.0f;
    const auto now = std::chrono::steady_clock::now();
    const float clock = renderer.shader_clock(); // the shaders' wind clock (ADR-0999)
    // View culling (ADR-0996): hair whose box neither shows in the view nor shadows it is still
    // simulated but not rebuilt or drawn. Needs the frame's aspect (last frame's size; none yet:
    // no culling).
    const std::uint32_t last_w = renderer.last_render_width(), last_h = renderer.last_render_height();
    const bool cull = last_w > 0 && last_h > 0;
    math::Frustum view_frustum{}, shadow_frustum{};
    Vec3 shadow_sweep{};
    bool shadow_test = false;
    if (cull) {
        const float aspect = static_cast<float>(last_w) / static_cast<float>(last_h);
        view_frustum = math::Frustum::from_matrix(camera.projection(aspect) * camera.view);
        if (sun && sun->shadows && sun->intensity > 0 && length(sun->direction) > 1e-6f) {
            render::Camera3D sc = camera;
            sc.z_far = std::max(std::min(camera.z_far, std::max(sun->shadow_distance, 0.0f)), camera.z_near * 2.0f);
            shadow_frustum = math::Frustum::from_matrix(sc.projection(aspect) * sc.view);
            shadow_sweep = normalize(sun->direction) * 1.0e4f; // casters at any height above the view
            shadow_test = true;
        }
    }
    // Local shadow lights (ADR-1283): a point or spot light whose range reaches the view can
    // throw the shadow of hair outside the view into it, so such hair stays while its box is in
    // the light's range (and, for a spot light, its cone).
    struct LocalCaster {
        Vec3 position;
        float range;
        Vec3 axis{};          // spot direction; zero for a point light
        float cos_angle{-1};  // spot outer half-angle
        float sin_angle{0};
    };
    std::vector<LocalCaster> local_casters;
    if (cull && rs.local_shadows) {
        const auto add = [&](LocalCaster l, bool shadows, float intensity) {
            if (!shadows || !(intensity > 0) || !(l.range > 0) || !std::isfinite(l.range)) return;
            const Vec3 r{l.range, l.range, l.range};
            if (view_frustum.intersects(Aabb{l.position - r, l.position + r})) local_casters.push_back(l);
        };
        for (const auto& l : renderer.added_point_lights()) add({l.position, l.range}, l.cast_shadows, l.intensity);
        for (const auto& l : renderer.added_spot_lights()) {
            LocalCaster c{l.position, l.range};
            const float half = std::isfinite(l.outer_angle) ? std::clamp(l.outer_angle, 0.0f, 3.1415926f) : 3.1415926f;
            if (length(l.direction) > 1e-6f && half < 1.5707963f) { // wider cones: the range sphere
                c.axis = normalize(l.direction);
                c.cos_angle = std::cos(half);
                c.sin_angle = std::sin(half);
            }
            add(c, l.cast_shadows, l.intensity);
        }
    }
    const auto in_view = [&](const Aabb& b) {
        if (!cull || !b.valid()) return true;
        const Vec3 c = b.center(), e = b.extents();
        if (!box_outside(view_frustum, c, e, {})) return true;
        if (shadow_test && !box_outside(shadow_frustum, c, e, shadow_sweep)) return true;
        for (const LocalCaster& l : local_casters) {
            const Vec3 d{std::max(std::fabs(l.position.x - c.x) - e.x, 0.0f), std::max(std::fabs(l.position.y - c.y) - e.y, 0.0f),
                         std::max(std::fabs(l.position.z - c.z) - e.z, 0.0f)};
            if (dot(d, d) > l.range * l.range) continue; // the box is out of the light's range
            if (l.cos_angle <= -1.0f) return true;
            // Spot: the box's bounding sphere against the cone (outside only when the sphere
            // lies wholly beyond the cone's slanted side or behind its apex).
            const Vec3 v = c - l.position;
            const float radius = length(e), along = dot(v, l.axis);
            if (along < -radius) continue;
            const float across = length(v - l.axis * along);
            if (across * l.cos_angle - along * l.sin_angle <= radius) return true;
        }
        return false;
    };
    std::vector<groom::Capsule> body; // this groom's body colliders, world space
    w.each<groom::GroomComponent, scene::WorldTransform>(
        [&](scene::Entity e, const groom::GroomComponent& c, const scene::WorldTransform& wt) {
            if (!c.enabled) return;
            body.clear();
            if (!stage_checked) {
                stage = renderer.strand_vertex_stage();
                stage_checked = true;
            }
            // ADR-2308: without strand shaders the hair draws as cards.
            const Uuid id = scene.uuid(e);
            Instance& inst = instances_[id];
            inst.seen = calls_;
            Vec3 pos, scale;
            Quat rot;
            decompose(wt.matrix, pos, rot, scale);
            const float s = std::max({std::abs(scale.x), std::abs(scale.y), std::abs(scale.z), 1e-4f});
            const groom::Attachment at{pos, rot, s};
            const bool on_mesh = c.surface == groom::GroomSurface::Mesh;
            const auto* mr = on_mesh ? w.get<scene::MeshRendererComponent>(e) : nullptr;
            const auto* sk = on_mesh ? w.get<animation::SkinnedMeshComponent>(e) : nullptr;
            const GpuModel* gm = nullptr;
            if (on_mesh) {
                if (!mr || mr->mesh_asset.is_nil()) {
                    if (!inst.failed || !(inst.key == c))
                        GAMUT_LOG_WARN("groom", "groom on '{}': surface 'mesh' needs a MeshRenderer with a model on the same entity",
                                       id.to_string());
                    inst.key = c;
                    inst.failed = true;
                    inst.layers.clear();
                    return;
                }
                auto model = assets.model(mr->mesh_asset);
                if (!model) return; // pending or missing: the MeshRenderer reports it
                gm = *model;
            }
            const bool mesh_changed = on_mesh && (inst.tried_model != mr->mesh_asset || inst.tried_index != mr->mesh_index);
            // ADR-1918: live fields (wind, LOD, shading, animation) do not regrow the hair.
            if (!groom::same_build(inst.key, c) || mesh_changed || (!on_mesh && inst.mesh) || inst.reload) {
                inst.key = c;
                inst.reload = false;
                inst.anim_time = 0.0f;
                inst.failed = false;
                inst.layers.clear();
                inst.groom = {};
                inst.mesh.reset();
                inst.stepped = false;
                // ADR-1929: an authored .vgroom instead of grown regions.
                std::optional<groom::Groom> authored;
                if (!c.asset.empty()) {
                    auto read = [&]() -> Result<groom::Groom> {
                        assets::AssetDatabase* db = assets.database();
                        if (!db) return make_error(ErrorCode::NotFound, "no asset database to read it from");
                        const assets::AssetRecord* rec = db->find_path(c.asset);
                        if (!rec) return make_error(ErrorCode::NotFound, "no such asset");
                        auto text = fs::read_text(db->source_path(*rec));
                        if (!text) return text.error();
                        return groom::parse_groom(*text);
                    };
                    auto g = read();
                    if (!g) {
                        GAMUT_LOG_WARN("groom", "groom on '{}': asset '{}': {}", id.to_string(), c.asset, g.error().message);
                        inst.failed = true;
                        return;
                    }
                    authored = std::move(*g);
                }
                if (!on_mesh) {
                    if (authored) {
                        auto g = groom::bind_authored_groom(c, *authored);
                        if (!g) {
                            GAMUT_LOG_WARN("groom", "groom on '{}': asset '{}': {}", id.to_string(), c.asset, g.error().message);
                            inst.failed = true;
                            return;
                        }
                        inst.groom = std::move(*g);
                    } else {
                        inst.groom = groom::build_component_groom(c);
                    }
                } else {
                    // Grow on the triangles skinned to bind_joint (ADR-0974). The GPU copy has no
                    // CPU vertices, so the geometry is read once from the asset database.
                    auto fail = [&](std::string_view why) {
                        GAMUT_LOG_WARN("groom", "groom on '{}': {}", id.to_string(), why);
                        inst.failed = true;
                    };
                    inst.tried_model = mr->mesh_asset;
                    inst.tried_index = mr->mesh_index;
                    assets::AssetDatabase* db = assets.database();
                    if (!db) return fail("no asset database to read the mesh from");
                    auto geo = db->load_model_geometry(mr->mesh_asset);
                    if (!geo) return fail(geo.error().message);
                    if (mr->mesh_index >= geo->meshes.size()) return fail("mesh index out of range");
                    const render::MeshData& md = geo->meshes[mr->mesh_index].data;
                    auto ms = std::make_unique<MeshSurface>();
                    ms->model = mr->mesh_asset;
                    ms->mesh_index = mr->mesh_index;
                    std::vector<Vec3> positions(md.vertices.size()), normals(md.vertices.size());
                    for (std::size_t v = 0; v < md.vertices.size(); ++v) {
                        positions[v] = md.vertices[v].position;
                        normals[v] = md.vertices[v].normal;
                    }
                    std::vector<float> weight;
                    std::vector<char> in_tree;
                    const std::int32_t node = find_node(*geo, c.bind_joint);
                    ms->skinned = sk && md.skinned() && sk->skin < geo->skins.size();
                    if (ms->skinned) {
                        if (node < 0) return fail(std::format("no joint named '{}' in the model", c.bind_joint));
                        const assets::ModelSkin& skin = geo->skins[sk->skin];
                        in_tree.assign(skin.joints.size(), 0);
                        for (std::size_t j = 0; j < skin.joints.size(); ++j) {
                            in_tree[j] = descends_from(*geo, skin.joints[j], node) ? 1 : 0;
                            if (skin.joints[j] == static_cast<std::uint32_t>(node)) ms->head_joint = static_cast<std::int32_t>(j);
                        }
                        weight.assign(md.vertices.size(), 0.0f);
                        for (std::size_t v = 0; v < md.skin.size(); ++v)
                            for (int k = 0; k < 4; ++k) {
                                const std::uint16_t j = md.skin[v].joints[k];
                                if (j < in_tree.size() && in_tree[j]) weight[v] += md.skin[v].weights[k];
                            }
                    }
                    auto sel = groom::select_surface(positions, normals, md.indices, weight, std::clamp(c.bind_weight, 0.0f, 1.0f));
                    if (!sel) return fail(sel.error().message);
                    ms->selection = std::move(*sel);
                    if (ms->skinned) {
                        ms->skin.reserve(ms->selection.source_vertices.size());
                        for (const std::uint32_t v : ms->selection.source_vertices) ms->skin.push_back(md.skin[v]);
                    }
                    // ADR-1506: brows and lashes are placed from the eye joints when the skin has two.
                    std::optional<groom::Eyes> eyes;
                    if (ms->skinned) eyes = find_eyes(*geo, geo->skins[sk->skin]);
                    // ADR-1918: skin joints named rig_bones... drive the scalp. Node order puts
                    // parents first; a bone's parent is its nearest ancestor that is also a bone.
                    if (ms->skinned && c.rig == groom::HairRigSource::Skeleton && !c.rig_bones.empty()) {
                        const assets::ModelSkin& skin = geo->skins[sk->skin];
                        const std::string want = lower(c.rig_bones);
                        std::vector<std::pair<std::uint32_t, std::uint32_t>> found; // node, skin joint
                        for (std::uint32_t j = 0; j < skin.joints.size() && j < skin.inverse_bind.size(); ++j)
                            if (skin.joints[j] < geo->nodes.size() && lower(geo->nodes[skin.joints[j]].name).starts_with(want))
                                found.emplace_back(skin.joints[j], j);
                        std::sort(found.begin(), found.end());
                        for (const auto& [nd, j] : found) {
                            groom::HairJoint hj;
                            const Mat4 bind = inverse(skin.inverse_bind[j]);
                            Vec3 sc;
                            decompose(bind, hj.position, hj.rotation, sc);
                            for (std::int32_t up = geo->nodes[nd].parent; up >= 0 && hj.parent == groom::kNoJoint;
                                 up = geo->nodes[static_cast<std::size_t>(up)].parent)
                                for (std::size_t k = 0; k < ms->bones.size(); ++k)
                                    if (found[k].first == static_cast<std::uint32_t>(up)) hj.parent = static_cast<std::uint32_t>(k);
                            ms->bones.push_back(j);
                            ms->bone_joints.push_back(hj);
                            ms->bone_bind.push_back(bind);
                        }
                    }
                    if (authored) {
                        Result<groom::Groom> g = make_error(ErrorCode::InvalidArgument, "unbound");
                        if (!c.source_head.is_nil()) {
                            auto source = source_head_surface(*db, c.source_head, c.source_head_mesh, c.bind_joint, c.bind_weight);
                            if (!source) return fail(std::format("source head: {}", source.error().message));
                            std::optional<groom::LandmarkPairs> marks;
                            if (!c.landmarks.empty()) { // ADR-2310
                                if (c.landmarks.find("..") != std::string::npos)
                                    return fail(std::format("landmarks '{}': must be a path inside assets/", c.landmarks));
                                auto text = fs::read_text(db->assets_dir() / fs::Path(c.landmarks));
                                if (!text) return fail(std::format("landmarks '{}': {}", c.landmarks, text.error().message));
                                auto parsed = groom::parse_landmarks(*text);
                                if (!parsed) return fail(std::format("landmarks '{}': {}", c.landmarks, parsed.error().message));
                                marks = std::move(*parsed);
                            }
                            groom::FitReport report;
                            g = groom::bind_authored_groom(c, *authored, ms->selection.surface, *source, &report, marks ? &*marks : nullptr);
                            if (g && report.centres)
                                GAMUT_LOG_INFO("groom", "groom on '{}': fitted from the source head ({} centres, roots within {:.3g} mm)",
                                               id.to_string(), report.centres, report.max_root_offset * 1000.0f);
                        } else {
                            g = groom::bind_authored_groom(c, *authored, ms->selection.surface);
                        }
                        if (!g) return fail(std::format("asset '{}': {}", c.asset, g.error().message));
                        inst.groom = std::move(*g);
                        ms->rest_head = groom::fit_sphere(ms->selection.surface.positions);
                    } else {
                        inst.groom = groom::build_surface_groom(c, ms->selection.surface, c.face_forward, &ms->rest_head,
                                                                eyes ? &*eyes : nullptr);
                    }
                    // The head's shape for collisions: brow, ears and a flat back of the skull,
                    // which the fitted sphere cannot follow (ADR-0992).
                    // Built off the frame (ADR-0994): about 40 ms per 4 000 triangles would
                    // otherwise stall the frame the groom loads on.
                    if (jobs) {
                        auto build = std::make_shared<MeshSurface::FieldBuild>();
                        build->surface = ms->selection.surface;
                        ms->field_build = build;
                        jobs->submit(
                            [build] {
                                build->field = groom::build_distance_field(build->surface);
                                build->ready.store(true, std::memory_order_release);
                            },
                            nullptr, jobs::Priority::Background);
                    } else {
                        ms->field = groom::build_distance_field(ms->selection.surface);
                    }
                    if (ms->skinned) fit_body_capsules(md, in_tree, inst.groom, ms->rest_head, ms->body);
                    inst.layers.resize(inst.groom.layers.size());
                    for (std::size_t i = 0; i < inst.groom.layers.size(); ++i) {
                        auto b = groom::bind_layer(inst.groom.layers[i], ms->selection.surface);
                        if (!b) return fail(b.error().message);
                        inst.layers[i].binding = std::move(*b);
                        ms->needed.insert(ms->needed.end(), inst.layers[i].binding.vertices.begin(),
                                          inst.layers[i].binding.vertices.end());
                    }
                    std::sort(ms->needed.begin(), ms->needed.end());
                    ms->needed.erase(std::unique(ms->needed.begin(), ms->needed.end()), ms->needed.end());
                    ms->deformed.assign(ms->selection.surface.positions.size(), Vec3{});
                    // Morph targets (expressions, correctives' shapes) on the roots' vertices only.
                    if (!md.morphs.empty()) {
                        std::vector<groom::MorphTargetView> views;
                        views.reserve(md.morphs.size());
                        for (const render::MorphTarget& mt : md.morphs) views.push_back({mt.vertices, mt.positions});
                        ms->morphs = groom::select_morphs(ms->selection, ms->needed, views);
                        ms->default_weights = md.morph_weights;
                    }
                    GAMUT_LOG_INFO("groom", "groom on '{}': grew {} layers on {} triangles skinned to '{}', {} body colliders",
                                   id.to_string(), inst.groom.layers.size(), ms->selection.surface.indices.size() / 3, c.bind_joint,
                                   ms->body.size());
                    inst.mesh = std::move(ms);
                }
                inst.layers.resize(inst.groom.layers.size());
                for (std::size_t i = 0; i < inst.groom.layers.size(); ++i)
                    inst.layers[i].settings.kinematic = !c.simulate || kinematic_region(inst.groom.layers[i].region);
            }
            if (inst.failed || inst.groom.layers.empty()) return;
            Vec3 air = c.wind; // plus the scene wind at the head, once it is known (ADR-0999)
            const float stiff = std::isfinite(c.stiffness) ? std::max(c.stiffness, 0.0f) : 1.0f;
            const float grav = std::isfinite(c.gravity) ? std::max(c.gravity, 0.0f) : 1.0f;
            const auto layer_settings = [&](const LayerState& ls) {
                groom::SimSettings ss = ls.settings;
                ss.gravity = {0, -9.81f * grav, 0};
                ss.solver = c.solver; // ADR-1911
                ss.wind = air;
                ss.wind_eddy = std::isfinite(c.wind_eddy) ? std::clamp(c.wind_eddy, 0.0f, 1.0f) : 0.0f;
                ss.volume = ls.settings.kinematic || !std::isfinite(c.volume) ? 0.0f : std::clamp(c.volume, 0.0f, 1.0f);
                ss.global_stiffness = std::clamp(ss.global_stiffness * stiff, 0.0f, 1.0f);
                ss.local_stiffness = std::clamp(ss.local_stiffness * stiff, 0.0f, 1.0f);
                return ss;
            };
            // Sag-free styling (ADR-0981): solve once per build for shape targets whose equilibrium
            // under this gravity and stiffness is the grown style, in groom space (upright).
            const auto settle = [&] {
                for (LayerState& ls : inst.layers)
                    if (!ls.settings.kinematic) ls.sim.settle_rest(layer_settings(ls), 4, jobs);
                // ADR-1918: the component's hair rig per simulated layer, built with the sim.
                for (std::size_t i = 0; i < inst.layers.size(); ++i) {
                    LayerState& ls = inst.layers[i];
                    ls.rig.reset();
                    if (!groom::rigs_layer(c, inst.groom.layers[i])) continue;
                    const std::span<const groom::HairJoint> bones =
                        inst.mesh ? std::span<const groom::HairJoint>(inst.mesh->bone_joints) : std::span<const groom::HairJoint>{};
                    if (c.rig == groom::HairRigSource::Skeleton && !inst.mesh) {
                        GAMUT_LOG_WARN("groom", "groom on '{}': rig 'skeleton' needs surface 'mesh'", id.to_string());
                        continue;
                    }
                    auto r = groom::build_component_rig(c, inst.groom.layers[i], bones);
                    if (!r) {
                        GAMUT_LOG_WARN("groom", "groom on '{}': no hair rig: {}", id.to_string(), r.error().message);
                        continue;
                    }
                    ls.rig = std::make_unique<groom::ComponentRig>(std::move(*r));
                }
            };
            // Surface Mesh: deform the bound vertices (linear blend skinning on the CPU, only the
            // few hundred the roots read) and derive the head collider from the head joint.
            Vec3 head_centre = pos;
            float head_radius = c.head_radius * s;
            if (MeshSurface* ms = inst.mesh.get()) {
                const bool skinned = ms->skinned && sk && gm &&
                                     groom_skin_matrices(scene, e, mr->mesh_asset, *gm, sk->skin, sk->skeleton, ms->joints);
                // Morph weights as the mesh renderer picks them: the entity's own, else its parent
                // node's (the Animator writes the node entity), else glTF node.weights, else the
                // mesh defaults. The morphed rest is then skinned like the base positions.
                const std::vector<Vec3>* rest_ptr = &ms->selection.surface.positions;
                if (!ms->morphs.empty()) {
                    const auto* h = w.get<scene::Hierarchy>(e);
                    const scene::Entity parent = h ? h->parent : scene::Entity{};
                    const auto* mw = w.get<animation::MorphWeightsComponent>(e);
                    if (!mw && parent != scene::Entity{}) mw = w.get<animation::MorphWeightsComponent>(parent);
                    std::span<const float> weights = ms->default_weights;
                    if (mw) {
                        weights = mw->weights;
                    } else if (gm && !gm->node_morph_weights.empty()) {
                        const auto* own = w.get<scene::Name>(e);
                        const auto* up = parent != scene::Entity{} ? w.get<scene::Name>(parent) : nullptr;
                        for (const auto& [nd, nw] : gm->node_morph_weights)
                            if ((own && own->value == nd) || (up && up->value == nd)) {
                                weights = nw;
                                break;
                            }
                    }
                    // Corrective shapes driven by joint rotations (ADR-0220), as the mesh draws.
                    if (skinned && groom_corrective_weights(scene, mr->mesh_asset, *gm, sk->skin, ms->mesh_index, sk->skeleton, weights,
                                                            ms->weights))
                        weights = ms->weights;
                    if (groom::morph_surface(ms->morphs, weights, ms->selection.surface.positions, ms->needed, ms->morphed))
                        rest_ptr = &ms->morphed;
                }
                const auto& rest = *rest_ptr;
                for (const std::uint32_t v : ms->needed) {
                    if (!skinned) {
                        ms->deformed[v] = wt.matrix.transform_point(rest[v]);
                        continue;
                    }
                    const render::SkinVertex& sv = ms->skin[v];
                    Vec3 p{};
                    float wsum = 0;
                    for (int k = 0; k < 4; ++k) {
                        if (sv.weights[k] <= 0 || sv.joints[k] >= ms->joints.size()) continue;
                        p = p + ms->joints[sv.joints[k]].transform_point(rest[v]) * sv.weights[k];
                        wsum += sv.weights[k];
                    }
                    ms->deformed[v] = wsum > 0 ? p * (1.0f / wsum) : wt.matrix.transform_point(rest[v]);
                }
                const Mat4& head_m = skinned && ms->head_joint >= 0 && static_cast<std::size_t>(ms->head_joint) < ms->joints.size()
                                         ? ms->joints[static_cast<std::size_t>(ms->head_joint)]
                                         : wt.matrix;
                {
                    Vec3 hp, hs;
                    math::Quat hr;
                    decompose(head_m, hp, hr, hs);
                    ms->field_at = {hp, hr, (hs.x + hs.y + hs.z) / 3.0f};
                }
                if (ms->field_build && ms->field_build->ready.load(std::memory_order_acquire)) {
                    ms->field = std::move(ms->field_build->field);
                    ms->field_build.reset();
                }
                head_centre = head_m.transform_point(ms->rest_head.centre);
                // ADR-1918: hair bones relative to the head (the roots' frames carry the head),
                // as poses in the mesh's bind space: inverse(head) x skin x bind.
                ms->bone_pose.clear();
                if (skinned && !ms->bones.empty()) {
                    const Mat4 to_rest = inverse(head_m);
                    ms->bone_pose.resize(ms->bones.size());
                    for (std::size_t k = 0; k < ms->bones.size(); ++k) {
                        const std::uint32_t j = ms->bones[k];
                        const Mat4 m = j < ms->joints.size() ? to_rest * ms->joints[j] * ms->bone_bind[k] : ms->bone_bind[k];
                        Vec3 sc;
                        decompose(m, ms->bone_pose[k].position, ms->bone_pose[k].rotation, sc);
                    }
                }
                head_radius = ms->rest_head.radius * s;
                for (LayerState& ls : inst.layers) groom::bound_roots(ls.binding, ms->deformed, s, ls.roots);
                if (!inst.stepped) {
                    for (std::size_t i = 0; i < inst.layers.size(); ++i) inst.layers[i].sim.reset(inst.groom.layers[i], inst.layers[i].roots);
                    settle();
                }
                if (skinned)
                    for (const GroomBodyCapsule& bc : ms->body)
                        if (bc.joint < ms->joints.size())
                            body.push_back({ms->joints[bc.joint].transform_point(bc.a), ms->joints[bc.joint].transform_point(bc.b), bc.radius * s});
            } else if (!inst.stepped) {
                for (std::size_t i = 0; i < inst.layers.size(); ++i) inst.layers[i].sim.reset(inst.groom.layers[i], at);
                settle();
            }
            ++stats.grooms;
            // Projected head height drives the LOD.
            const float dist = std::max(length(head_centre - camera.position), camera.z_near);
            const float px = 2.0f * head_radius / (dist * pixel);
            float dt = 0.0f;
            if (inst.stepped) dt = std::chrono::duration<float>(now - inst.last_step).count();
            const bool step = !inst.stepped || dt >= 0.001f; // several views in one frame share one step
            if (step) {
                inst.last_step = now;
                inst.stepped = true;
            }
            dt = std::clamp(dt, 0.0f, 1.0f / 20.0f);
            // Simulation LOD (ADR-0995): small heads step at half the substeps, tiny ones follow
            // the rest pose; the hair_detail setting scales it as the strand LOD. Several views in
            // one frame: the first one that steps decides.
            if (step) inst.sim_lod = groom::select_sim_lod(px * detail, c.quality, c.sim_pixels, inst.sim_lod);
            inst.last_pixels = px * detail;
            inst.last_lod.assign(inst.layers.size(), groom::Lod{-1.0f, 0});
            inst.last_tier.assign(inst.layers.size(), groom::GroomTier::Strands);
            const groom::Sphere head{head_centre, head_radius * 0.97f};
            if (env && std::isfinite(c.scene_wind) && c.scene_wind > 0)
                air = air + render::wind_at(*env, head_centre, clock) * std::min(c.scene_wind, 4.0f);
            if (!(std::isfinite(air.x) && std::isfinite(air.y) && std::isfinite(air.z))) air = {};
            const float anim_t = inst.anim_time + (step ? dt : 0.0f); // ADR-1918
            if (step) inst.anim_time = std::fmod(anim_t, 3600.0f);
            for (std::size_t li = 0; li < inst.layers.size(); ++li) {
                const groom::Layer& layer = inst.groom.layers[li];
                LayerState& ls = inst.layers[li];
                const std::span<const groom::Attachment> roots =
                    inst.mesh ? std::span<const groom::Attachment>(ls.roots) : std::span<const groom::Attachment>(&at, 1);
                if (step) {
                    const groom::SimSettings ss = groom::sim_lod_settings(layer_settings(ls), inst.sim_lod);
                    // A mesh head collides with its distance field; the fitted sphere would
                    // hold hair off its flat parts. The procedural head is that sphere.
                    // The procedural head's own field once built (ADR-1912): the sphere embeds
                    // the narrower sides of its ellipsoid and pulls the scalp's guides apart.
                    const groom::DistanceField* proc = inst.mesh ? nullptr : groom::unit_head_field(jobs);
                    const bool field = (inst.mesh && !inst.mesh->field.empty()) || proc;
                    if (inst.mesh && field) ls.sim.set_field(&inst.mesh->field, inst.mesh->field_at);
                    if (proc) ls.sim.set_field(proc, groom::Attachment{at.position, at.rotation, at.scale * c.head_radius});
                    if (layer.cache.frames > 1 && c.play_cache) { // ADR-2312: the baked guides lead
                        (void)groom::animate_guide_cache(c, layer, anim_t, ls.cache_pose, ls.sim);
                    } else if (ls.rig) {
                        const std::span<const groom::JointPose> bones =
                            inst.mesh ? std::span<const groom::JointPose>(inst.mesh->bone_pose) : std::span<const groom::JointPose>{};
                        (void)groom::animate_component_rig(*ls.rig, c, layer, anim_t, ls.sim, bones);
                    }
                    if (dt <= 0.0f)
                        ls.sim.snap(roots);
                    else
                        ls.sim.step(dt, roots, ss, field ? std::span<const groom::Sphere>{} : std::span(&head, 1), body, jobs);
                    stats.groom_guides += ls.sim.guide_count();
                    ls.fresh = true;
                }
                // Culling (ADR-0996): the guide points padded by the farthest a strand point
                // strays from its guides.
                if (ls.reach < 0) {
                    const groom::Style& st = layer.style;
                    const float spread = std::max(st.curl_radius, 0.0f) + std::max(st.frizz, 0.0f) * groom::kFrizzFlyaway * st.length * 1.7321f;
                    float off = 0;
                    for (const groom::Strand& sd : layer.strands) off = std::max(off, length(sd.offset));
                    // Widths grow up to 1 / sqrt(0.02) at the farthest strand LOD (more only up to a pixel, ADR-1926).
                    ls.reach = off + spread + std::max(st.root_width, st.tip_width) * 8.0f + 0.002f;
                }
                {
                    Aabb b;
                    for (const Vec3& p : ls.sim.positions()) b.expand(p);
                    if (b.valid()) {
                        b.min = b.min - Vec3{ls.reach, ls.reach, ls.reach};
                        b.max = b.max + Vec3{ls.reach, ls.reach, ls.reach};
                    }
                    if (!in_view(b)) {
                        ls.skipped = true;
                        if (ls.clump_draw) ls.clump_draw->skipped = true;
                        continue;
                    }
                }
                groom::Lod lod = groom::select_lod(px * detail, c.quality, layer.style);
                // ADR-1926: thinned strands widen to keep their drawn area up to one pixel here.
                if (lod.strands < 1.0f) lod.max_width = dist * pixel;
                if (li < inst.last_lod.size()) inst.last_lod[li] = lod;
                // ADR-1924: a small head draws the clump tier, one card-wide strand per clump on
                // the same simulated guides, instead of strands thinned until the hair turns
                // see-through. Built the first time the layer is drawn small enough.
                // (Clumps are at most one per guide, so the guide count tells when one could be wanted.)
                if (!ls.clump_tried &&
                    groom::select_tier(layer, layer.guides.size(), lod, groom::GroomTier::Strands) == groom::GroomTier::Clumps) {
                    ls.clump_tried = true;
                    if (auto t = groom::make_clump_tier(layer)) {
                        ls.clump_layer = std::move(*t);
                        ls.clump_draw = std::make_unique<LayerState>();
                        // Clump strands are card wide: widen the layer's cull pad to match.
                        const groom::Style& cs = ls.clump_layer.style;
                        for (const groom::Strand& sd : ls.clump_layer.strands)
                            ls.reach = std::max(ls.reach, sd.width * std::max(cs.root_width, cs.tip_width) + 0.002f);
                    }
                }
                ls.tier = groom::select_tier(layer, ls.clump_draw ? ls.clump_layer.strands.size() : 0, lod, ls.tier);
                const bool far = ls.tier == groom::GroomTier::Clumps && ls.clump_draw;
                if (li < inst.last_tier.size()) inst.last_tier[li] = far ? groom::GroomTier::Clumps : groom::GroomTier::Strands;
                LayerState& d = far ? *ls.clump_draw : ls; // the draw caches of the tier in use
                const groom::Layer& dl = far ? ls.clump_layer : layer;
                const groom::Lod dlod = far ? groom::Lod{1.0f, lod.max_segments} : lod;
                if (far) {
                    d.fresh = d.fresh || ls.fresh;
                    ls.fresh = false;
                    ls.skipped = true; // its palette is stale when the strands come back
                } else if (ls.clump_draw) {
                    ls.clump_draw->skipped = true;
                }
                // ADR-2308: small heads on low settings, and devices without strand shaders,
                // draw the layer as hair cards posed from the guides.
                ls.on_cards = groom::wants_cards(px * detail, renderer.settings().hair_card_pixels, stage != nullptr, ls.on_cards);
                if (ls.on_cards) {
                    const Quat hq = inst.mesh && !ls.roots.empty() ? ls.roots[0].rotation : at.rotation;
                    if (draw_cards(ctx, renderer, ls, layer, ls.sim.positions(), hq, c,
                                   mix(mix(0x67726f6f6dull ^ 0xca4du, id.hi ^ (id.lo * 31u)), li))) {
                        if (li < inst.last_tier.size()) inst.last_tier[li] = groom::GroomTier::Cards;
                        ++stats.groom_card_layers;
                        continue;
                    }
                    ls.on_cards = false;
                }
                if (!stage) continue; // no strand shaders and no cards
                render::Material m;
                m.base_color = {1, 1, 1, 1};
                m.roughness = std::clamp(c.roughness, 0.05f, 1.0f);
                m.hair = true;
                m.hair_tilt = c.shift;
                m.hair_scatter = std::clamp(c.scatter, 0.0f, 1.0f) / 0.6f;
                m.vertex_stage = stage;
                m.shader_params[0] = {1.0f, pixel, 0.0015f, coverage_floor};
                const std::uint32_t strands_per = render::kStrandChunkStrands;
                // ADR-2625: close up, segments longer than ~6 pixels are drawn as Catmull-Rom
                // pieces, so curls stay round; far away the mesh is the plain one.
                const auto subdivisions = [&](std::uint32_t points) {
                    if (dlod.strands < 1.0f || points < 3) return 1u;
                    const float seg = dl.style.length / static_cast<float>(points - 1);
                    const std::uint32_t n = render::strand_subdivisions(seg / std::max(dist * pixel, 1e-9f));
                    stats.groom_subdivided_layers += n > 1 ? 1u : 0u;
                    return n;
                };
                // GPU path (ADR-0982): the compute pass interpolates strands from this frame's
                // guides into a palette the chunks draw from; only guides go up each frame.
                if (!d.gpu && !d.gpu_failed && renderer.strand_deform_supported())
                    d.gpu_failed = !build_gpu(ctx, d, dl);
                if (GpuStrands* g = d.gpu.get()) {
                    const groom::GpuDeformParams dp = groom::gpu_deform_params(dl, dlod);
                    if (dp.strands == 0) continue;
                    const std::span<const Vec3> guides = ls.sim.positions();
                    const bool same_lod = g->lod.strands == dlod.strands && g->lod.max_segments == dlod.max_segments &&
                                          g->lod.max_width == dlod.max_width;
                    // ADR-1500: guides that did not move since both regions were written need
                    // no deform; the previous region equals the current one (no motion).
                    const bool same_guides = same_points(d.built, guides);
                    if (d.fresh && !d.skipped && same_lod && same_guides && d.still) {
                        d.fresh = false;
                        ++stats.groom_reused;
                    }
                    if (d.fresh || d.skipped || !same_lod) {
                        render::StrandDeform job;
                        job.records = g->records;
                        job.output = g->output;
                        job.guides = guides;
                        job.strands = dp.strands;
                        job.points = dp.points;
                        job.per_guide = dp.per_guide;
                        job.segments = dp.segments;
                        job.style0 = dp.style0;
                        job.style1 = dp.style1;
                        job.style2 = dp.style2;
                        job.style3 = dp.style3;
                        if (dp.authored_points > 0) {
                            groom::authored_gpu_knots(dl, guides, d.knots);
                            job.knots = d.knots;
                            job.authored_points = dp.authored_points;
                        }
                        // New guide positions go to the other region, keeping the previous one
                        // for motion vectors. Back from culling, the previous region is stale:
                        // write both, so the hair reappears without a motion streak.
                        const int writes = d.skipped ? 2 : 1;
                        bool ok = true;
                        for (int wi = 0; wi < writes && ok; ++wi) {
                            if (d.fresh || d.skipped) g->current ^= 1u;
                            job.output_offset = g->current * g->region * 4;
                            ok = renderer.submit_strand_deform(job);
                        }
                        if (!ok) {
                            d.gpu.reset();
                            d.gpu_failed = true;
                            continue; // next frame deforms on the CPU
                        }
                        // Both regions hold these guides after a double write, or after a
                        // single write of guides equal to the last ones.
                        d.still = same_lod && (writes == 2 || (d.fresh && same_guides));
                        if (!same_guides) d.built.assign(guides.begin(), guides.end());
                        g->lod = dlod;
                        d.fresh = false;
                        d.skipped = false;
                        ++stats.groom_rebuilt;
                    }
                    const render::GpuMesh* mesh = chunk_mesh(ctx, dp.points, subdivisions(dp.points));
                    if (!mesh) continue;
                    // Per-guide boxes, then per-chunk unions of the guides its strands read.
                    const std::uint32_t per = dp.per_guide;
                    const std::size_t guide_count = guides.size() / per;
                    std::vector<Aabb>& gb = d.guide_bounds;
                    gb.assign(guide_count, Aabb{});
                    for (std::size_t gi = 0; gi < guide_count; ++gi)
                        for (std::uint32_t j = 0; j < per; ++j) gb[gi].expand(guides[gi * per + j]);
                    const float width_pad = std::max(dp.style1.y, dp.style1.z) * 1.2f + 0.002f;
                    const std::uint32_t chunks = render::strand_chunks(dp.strands);
                    const std::uint32_t mats = render::strand_chunk_matrices(dp.points);
                    for (std::uint32_t k = 0; k < chunks && k < g->chunk_guides.size(); ++k) {
                        Aabb b;
                        for (const std::uint32_t gi : g->chunk_guides[k])
                            if (gi < gb.size() && gb[gi].valid()) {
                                b.expand(gb[gi].min);
                                b.expand(gb[gi].max);
                            }
                        if (!b.valid()) continue;
                        const float pad = g->chunk_pad[k] + width_pad;
                        b.min = b.min - Vec3{pad, pad, pad};
                        b.max = b.max + Vec3{pad, pad, pad};
                        const std::uint64_t motion = mix(mix(mix(0x67726f6f6dull, id.hi ^ (id.lo * 31u)), li), k);
                        renderer.submit_skinned(*mesh, m, Mat4::identity(), g->output, g->current * g->region + k * mats, mats, b,
                                                motion);
                        ++stats.groom_chunks;
                    }
                    stats.groom_strands += dp.strands;
                    continue;
                }
                // ADR-1500: the same guides at the same LOD give the same strands, palette and
                // chunk bounds as the last build (another view this frame, or hair at rest).
                const std::span<const Vec3> guides = ls.sim.positions();
                const bool same_lod =
                    d.built_lod.strands == dlod.strands && d.built_lod.max_segments == dlod.max_segments &&
                    d.built_lod.max_width == dlod.max_width;
                if (same_lod && same_points(d.built, guides)) {
                    ++stats.groom_reused;
                } else {
                    groom::deform_strands(dl, guides, dlod, d.strands, jobs);
                    d.built.assign(guides.begin(), guides.end());
                    d.built_lod = dlod;
                    ++stats.groom_rebuilt;
                    d.chunk_count = 0;
                    d.chunk_bounds.clear();
                    if (d.strands.strands > 0) {
                        const std::uint32_t points = d.strands.points_per_strand;
                        d.chunk_count =
                            render::pack_strand_chunks(d.strands.points, d.strands.colors, points, d.palette, d.strands.appearance);
                        d.chunk_bounds.assign(d.chunk_count, Aabb{});
                        for (std::uint32_t k = 0; k < d.chunk_count; ++k) {
                            Aabb& b = d.chunk_bounds[k];
                            const std::uint32_t first = k * strands_per;
                            const std::uint32_t last = std::min(first + strands_per, d.strands.strands);
                            float wmax = 0;
                            for (std::uint32_t si = first; si < last; ++si)
                                for (std::uint32_t j = 0; j < points; ++j) {
                                    const Vec4 p = d.strands.points[static_cast<std::size_t>(si) * points + j];
                                    b.expand({p.x, p.y, p.z});
                                    wmax = std::max(wmax, p.w);
                                }
                            if (!b.valid()) continue;
                            const Vec3 pad{wmax + 0.002f, wmax + 0.002f, wmax + 0.002f};
                            b.min = b.min - pad;
                            b.max = b.max + pad;
                        }
                    }
                }
                d.fresh = false;
                d.skipped = false;
                if (d.strands.strands == 0 || d.chunk_count == 0) continue;
                const std::uint32_t points = d.strands.points_per_strand;
                const render::GpuMesh* mesh = chunk_mesh(ctx, points, subdivisions(points));
                if (!mesh) continue;
                const std::uint32_t per = render::strand_chunk_matrices(points);
                for (std::uint32_t k = 0; k < d.chunk_count; ++k) {
                    const Aabb& b = d.chunk_bounds[k];
                    if (!b.valid()) continue;
                    const std::uint64_t motion = mix(mix(mix(0x67726f6f6dull, id.hi ^ (id.lo * 31u)), li), k);
                    renderer.submit_skinned(*mesh, m, Mat4::identity(),
                                            std::span<const Mat4>(d.palette).subspan(static_cast<std::size_t>(k) * per, per), b,
                                            motion);
                    ++stats.groom_chunks;
                }
                stats.groom_strands += d.strands.strands;
            }
        });
    // Forget grooms whose entity is gone (or disabled) for a while.
    std::erase_if(instances_, [&](const auto& kv) { return calls_ - kv.second.seen > 600; });
}

std::size_t GroomCache::reload_assets(const std::vector<std::string>& paths) {
    const auto norm = [](std::string p) {
        std::replace(p.begin(), p.end(), '\\', '/');
        if (p.starts_with("assets/")) p.erase(0, 7);
        return p;
    };
    std::size_t marked = 0;
    for (auto& [id, inst] : instances_) {
        if (inst.key.asset.empty()) continue;
        const std::string mine = norm(inst.key.asset);
        for (const auto& p : paths)
            if (norm(p) == mine) {
                inst.reload = true;
                ++marked;
                break;
            }
    }
    return marked;
}

const groom::Groom* GroomCache::grown(const Uuid& entity, const groom::GroomComponent& component) const {
    const auto it = instances_.find(entity);
    if (it == instances_.end()) return nullptr;
    const Instance& inst = it->second;
    if (inst.failed || inst.reload || inst.groom.layers.empty() || !groom::same_build(inst.key, component)) return nullptr;
    if (component.surface == groom::GroomSurface::Mesh && !inst.mesh) return nullptr;
    return &inst.groom;
}

std::optional<groom::Groom> grown_groom(GpuAssetCache& cache, const Uuid& entity, const groom::GroomComponent& component) {
    if (const groom::Groom* g = cache.grooms().grown(entity, component)) return *g;
    return std::nullopt;
}

bool GroomCache::lod_report(const Uuid& entity, GroomLodReport& out) const {
    const auto it = instances_.find(entity);
    if (it == instances_.end() || !it->second.stepped) return false;
    const Instance& inst = it->second;
    out = {};
    out.head_pixels = inst.last_pixels;
    out.sim_tier = static_cast<std::uint8_t>(inst.sim_lod);
    out.layers = static_cast<std::uint32_t>(inst.layers.size());
    out.frame = inst.seen;
    float strands = 0.0f;
    for (std::size_t i = 0; i < inst.last_lod.size() && i < inst.groom.layers.size(); ++i) {
        const groom::Lod& l = inst.last_lod[i];
        if (l.strands < 0.0f) continue;
        const groom::Style& st = inst.groom.layers[i].style;
        const std::uint32_t full = st.render_segments ? st.render_segments : st.segments;
        ++out.layers_drawn;
        strands += l.strands;
        if (i < inst.last_tier.size() && inst.last_tier[i] == groom::GroomTier::Clumps) ++out.clump_layers;
        if (i < inst.last_tier.size() && inst.last_tier[i] == groom::GroomTier::Cards) ++out.card_layers;
        out.full_segments = std::max(out.full_segments, full);
        out.segments = std::max(out.segments, l.max_segments ? std::min(l.max_segments, full) : full);
    }
    out.strands = out.layers_drawn ? strands / static_cast<float>(out.layers_drawn) : 0.0f;
    return true;
}

} // namespace gamut::runtime
