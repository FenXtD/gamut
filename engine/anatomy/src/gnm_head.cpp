// SPDX-License-Identifier: Apache-2.0
// GNM Head (ADR-1138): reader for the baked asset, GNM's linear forward pass, ARKit shapes and GLB.
#include "gamut/anatomy/gnm_head.hpp"
#include "gamut/anatomy/mimic.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

namespace gamut::anatomy::embedded {
std::span<const std::uint8_t> kGnmHead();
}

namespace gamut::anatomy::gnm {
namespace {

using math::Vec3;

struct Reader {
    std::span<const std::uint8_t> data;
    std::size_t at{0};
    void need(std::size_t n) const {
        if (at + n > data.size()) throw std::runtime_error("gnm_head.bin: truncated");
    }
    template <class T>
    T get() {
        need(sizeof(T));
        T v;
        std::memcpy(&v, data.data() + at, sizeof(T));
        at += sizeof(T);
        return v;
    }
    template <class T>
    void array(std::vector<T>& out, std::size_t n) {
        need(n * sizeof(T));
        out.resize(n);
        if (n) std::memcpy(out.data(), data.data() + at, n * sizeof(T));
        at += n * sizeof(T);
    }
    std::string name() {
        const auto n = get<std::uint8_t>();
        need(n);
        std::string s(reinterpret_cast<const char*>(data.data() + at), n);
        at += n;
        return s;
    }
};

struct Shape { // sparse expression
    float scale{0};
    std::vector<std::uint32_t> index;
    std::vector<std::int16_t> delta; // 3 per index
};

// One identity shape: int8 with a scale per axis, on every source vertex (index empty) or on
// the listed ones (format 2 stores teeth and eye shapes sparse).
struct IdShape {
    std::array<float, 3> scale{};
    std::vector<std::uint32_t> index; // empty: dense
    std::vector<std::int8_t> q;       // 3 per (indexed) vertex
};

struct Decoder { // semantic sampler CVAE decoder (GNM semantic_sampler._MlpDecoder)
    std::uint32_t latent{0}, condition{0};
    struct Layer {
        std::uint32_t in{0}, out{0};
        bool relu{false};
        std::vector<float> kernel, bias; // kernel [in][out]
    };
    std::vector<Layer> layers;
};

struct Asset {
    Info info;
    std::vector<float> templ;            // nsrc * 3
    std::vector<std::uint32_t> render_src;
    std::vector<float> uv;               // nrender * 2
    std::vector<std::uint32_t> indices;  // ntri * 3
    std::vector<Component> components;
    std::vector<std::string> joint_names, identity_names, expression_names;
    std::vector<int> parents;
    std::vector<float> joint_templ;      // nj * 3
    std::vector<float> joint_basis;      // nid * nj * 3
    std::vector<float> weights;          // nsrc * nj
    std::vector<IdShape> id;
    std::vector<std::uint32_t> head_variant_index; // per identity component, its index in GNM HEAD
    std::vector<Shape> shapes;
    // Format-2 sections (ADR-2630).
    std::vector<std::uint32_t> mirror;      // GNM mirror_indices
    std::vector<float> id_mirror;           // nid * nid, [i][j]
    std::vector<Landmark> landmarks;
    std::vector<std::string> group_names;
    std::vector<std::vector<std::uint8_t>> group_bits;
    std::uint32_t npca{0};
    std::vector<std::string> pca_names;
    std::vector<float> gram, cross, o2p; // [nex][nex], [nex][npca], [npca][nex]
    std::vector<float> pgram;            // [npca][npca]
    std::uint32_t mask_vertices{0};      // vertices of GNM's expression mask
    Decoder id_decoder, ex_decoder;
};

Decoder read_decoder(Reader& r) {
    Decoder d;
    d.latent = r.get<std::uint32_t>();
    d.condition = r.get<std::uint32_t>();
    const std::uint32_t n = r.get<std::uint32_t>();
    std::uint32_t expect = d.latent + d.condition;
    for (std::uint32_t i = 0; i < n; ++i) {
        Decoder::Layer l;
        l.in = r.get<std::uint32_t>();
        l.out = r.get<std::uint32_t>();
        l.relu = r.get<std::uint32_t>() != 0;
        if (l.in != expect || l.out == 0 || l.out > 4096) throw std::runtime_error("gnm_head.bin: bad decoder layer");
        r.array(l.kernel, std::size_t(l.in) * l.out);
        r.array(l.bias, l.out);
        expect = l.out;
        d.layers.push_back(std::move(l));
    }
    return d;
}

const Asset& asset() {
    static const Asset A = [] {
        Asset a;
        Reader r{embedded::kGnmHead()};
        r.need(4);
        if (std::memcmp(r.data.data(), "GGNM", 4) != 0) throw std::runtime_error("gnm_head.bin: bad magic");
        r.at = 4;
        if (r.get<std::uint32_t>() != 2) throw std::runtime_error("gnm_head.bin: unsupported version");
        const std::uint32_t nsrc = r.get<std::uint32_t>(), nren = r.get<std::uint32_t>(), ntri = r.get<std::uint32_t>();
        const std::uint32_t nid = r.get<std::uint32_t>(), nex = r.get<std::uint32_t>(), nj = r.get<std::uint32_t>();
        const std::uint32_t ncomp = r.get<std::uint32_t>();
        if (nid != kIdentityCount || nex != kExpressionCount || nj != kJointCount)
            throw std::runtime_error("gnm_head.bin: unexpected dimensions");
        a.info = {nsrc, nren, ntri, nid, nex, nj};
        r.array(a.templ, std::size_t(nsrc) * 3);
        r.array(a.render_src, nren);
        r.array(a.uv, std::size_t(nren) * 2);
        r.array(a.indices, std::size_t(ntri) * 3);
        for (std::uint32_t c = 0; c < ncomp; ++c) {
            Component k;
            k.name = r.name();
            k.first_index = r.get<std::uint32_t>() * 3;
            k.index_count = r.get<std::uint32_t>() * 3;
            a.components.push_back(std::move(k));
        }
        for (std::uint32_t j = 0; j < nj; ++j) {
            a.joint_names.push_back(r.name());
            a.parents.push_back(r.get<std::int32_t>());
        }
        r.array(a.joint_templ, std::size_t(nj) * 3);
        r.array(a.joint_basis, std::size_t(nid) * nj * 3);
        r.array(a.weights, std::size_t(nsrc) * nj);
        a.id.resize(nid);
        std::vector<std::uint16_t> idx16;
        for (std::uint32_t i = 0; i < nid; ++i) {
            a.identity_names.push_back(r.name());
            a.head_variant_index.push_back(r.get<std::uint32_t>());
            IdShape& s = a.id[i];
            for (float& v : s.scale) v = r.get<float>();
            const std::uint32_t n = r.get<std::uint32_t>();
            if (n > nsrc) throw std::runtime_error("gnm_head.bin: identity support out of range");
            if (n < nsrc) {
                r.array(idx16, n);
                s.index.assign(idx16.begin(), idx16.end());
                for (const std::uint32_t v : s.index)
                    if (v >= nsrc) throw std::runtime_error("gnm_head.bin: identity index out of range");
            }
            r.array(s.q, std::size_t(n) * 3);
        }
        a.shapes.resize(nex);
        for (std::uint32_t e = 0; e < nex; ++e) {
            a.expression_names.push_back(r.name());
            Shape& s = a.shapes[e];
            s.scale = r.get<float>();
            const std::uint32_t n = r.get<std::uint32_t>();
            r.array(s.index, n);
            r.array(s.delta, std::size_t(n) * 3);
            for (const std::uint32_t v : s.index)
                if (v >= nsrc) throw std::runtime_error("gnm_head.bin: expression index out of range");
        }
        // Tagged sections until 0xFFFFFFFF; unknown tags are skipped.
        for (;;) {
            r.need(4);
            std::uint32_t mark;
            std::memcpy(&mark, r.data.data() + r.at, 4);
            if (mark == 0xFFFFFFFFu) {
                r.at += 4;
                break;
            }
            const std::string tag = r.name();
            const std::uint32_t len = r.get<std::uint32_t>();
            r.need(len);
            Reader s{r.data.subspan(r.at, len)};
            r.at += len;
            if (tag == "mirror") {
                s.array(a.mirror, nsrc);
                if (s.get<std::uint32_t>() != nid) throw std::runtime_error("gnm_head.bin: mirror size");
                s.array(a.id_mirror, std::size_t(nid) * nid);
                for (const std::uint32_t v : a.mirror)
                    if (v >= nsrc) throw std::runtime_error("gnm_head.bin: mirror index out of range");
            } else if (tag == "landmarks") {
                const std::uint32_t n = s.get<std::uint32_t>();
                std::vector<std::uint32_t> li;
                std::vector<float> lw;
                s.array(li, std::size_t(n) * 3);
                s.array(lw, std::size_t(n) * 3);
                for (std::uint32_t i = 0; i < n; ++i) {
                    Landmark l;
                    for (int k = 0; k < 3; ++k) {
                        l.vertex[std::size_t(k)] = li[i * 3 + std::size_t(k)];
                        l.weight[std::size_t(k)] = lw[i * 3 + std::size_t(k)];
                        if (l.vertex[std::size_t(k)] >= nsrc) throw std::runtime_error("gnm_head.bin: landmark out of range");
                    }
                    a.landmarks.push_back(l);
                }
            } else if (tag == "groups") {
                const std::uint32_t n = s.get<std::uint32_t>();
                for (std::uint32_t g = 0; g < n; ++g) {
                    a.group_names.push_back(s.name());
                    std::vector<std::uint8_t> bits;
                    s.array(bits, (nsrc + 7) / 8);
                    a.group_bits.push_back(std::move(bits));
                }
            } else if (tag == "pca_expression") {
                a.npca = s.get<std::uint32_t>();
                if (s.get<std::uint32_t>() != nex || a.npca == 0 || a.npca > 4096)
                    throw std::runtime_error("gnm_head.bin: pca_expression size");
                for (std::uint32_t i = 0; i < a.npca; ++i) a.pca_names.push_back(s.name());
                s.array(a.gram, std::size_t(nex) * nex);
                s.array(a.cross, std::size_t(nex) * a.npca);
                s.array(a.o2p, std::size_t(a.npca) * nex);
                s.array(a.pgram, std::size_t(a.npca) * a.npca);
                a.mask_vertices = s.get<std::uint32_t>();
            } else if (tag == "sampler.identity") {
                a.id_decoder = read_decoder(s);
            } else if (tag == "sampler.expression") {
                a.ex_decoder = read_decoder(s);
            }
        }
        if (r.at != r.data.size()) throw std::runtime_error("gnm_head.bin: trailing bytes");
        for (const std::uint32_t v : a.render_src)
            if (v >= nsrc) throw std::runtime_error("gnm_head.bin: render map out of range");
        for (const std::uint32_t v : a.indices)
            if (v >= nren) throw std::runtime_error("gnm_head.bin: triangle index out of range");
        return a;
    }();
    return A;
}

float at(std::span<const float> v, std::size_t i) { return i < v.size() ? v[i] : 0.0f; }

struct Mat3 {
    float m[3][3];
    Vec3 operator*(Vec3 v) const {
        return {m[0][0] * v.x + m[0][1] * v.y + m[0][2] * v.z, m[1][0] * v.x + m[1][1] * v.y + m[1][2] * v.z,
                m[2][0] * v.x + m[2][1] * v.y + m[2][2] * v.z};
    }
    Mat3 operator*(const Mat3& o) const {
        Mat3 r{};
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) r.m[i][j] = m[i][0] * o.m[0][j] + m[i][1] * o.m[1][j] + m[i][2] * o.m[2][j];
        return r;
    }
};

Mat3 rodrigues(Vec3 w) {
    const float a = math::length(w);
    Mat3 r{{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    if (a < 1e-12f) return r;
    const Vec3 k = w / a;
    const float c = std::cos(a), s = std::sin(a), t = 1 - c;
    r.m[0][0] = c + k.x * k.x * t;
    r.m[0][1] = k.x * k.y * t - k.z * s;
    r.m[0][2] = k.x * k.z * t + k.y * s;
    r.m[1][0] = k.y * k.x * t + k.z * s;
    r.m[1][1] = c + k.y * k.y * t;
    r.m[1][2] = k.y * k.z * t - k.x * s;
    r.m[2][0] = k.z * k.x * t - k.y * s;
    r.m[2][1] = k.z * k.y * t + k.x * s;
    r.m[2][2] = c + k.z * k.z * t;
    return r;
}

// Rest (bind-pose) source vertices with identity and expressions applied, and the rest joints.
void rest_pose(const Params& p, std::vector<Vec3>& verts, std::array<Vec3, kJointCount>& joints) {
    const Asset& A = asset();
    const std::size_t n = A.info.source_vertices;
    std::vector<double> acc(n * 3);
    for (std::size_t i = 0; i < n * 3; ++i) acc[i] = A.templ[i];
    for (std::size_t c = 0; c < kIdentityCount; ++c) {
        const float k = at(p.identity, c);
        if (k == 0.0f) continue;
        if (!std::isfinite(k)) continue;
        const IdShape& S = A.id[c];
        const std::int8_t* q = S.q.data();
        const double sx = double(k) * S.scale[0], sy = double(k) * S.scale[1], sz = double(k) * S.scale[2];
        if (S.index.empty()) {
            for (std::size_t v = 0; v < n; ++v) {
                acc[v * 3 + 0] += sx * q[v * 3 + 0];
                acc[v * 3 + 1] += sy * q[v * 3 + 1];
                acc[v * 3 + 2] += sz * q[v * 3 + 2];
            }
        } else {
            for (std::size_t i = 0; i < S.index.size(); ++i) {
                const std::size_t v = S.index[i];
                acc[v * 3 + 0] += sx * q[i * 3 + 0];
                acc[v * 3 + 1] += sy * q[i * 3 + 1];
                acc[v * 3 + 2] += sz * q[i * 3 + 2];
            }
        }
    }
    for (std::size_t e = 0; e < kExpressionCount; ++e) {
        const float k = at(p.expression, e);
        if (k == 0.0f) continue;
        const Shape& s = A.shapes[e];
        const double f = double(k) * s.scale;
        for (std::size_t i = 0; i < s.index.size(); ++i)
            for (int a = 0; a < 3; ++a) acc[std::size_t(s.index[i]) * 3 + std::size_t(a)] += f * s.delta[i * 3 + std::size_t(a)];
    }
    verts.resize(n);
    for (std::size_t v = 0; v < n; ++v) verts[v] = {float(acc[v * 3]), float(acc[v * 3 + 1]), float(acc[v * 3 + 2])};
    for (std::size_t j = 0; j < kJointCount; ++j) {
        double x = A.joint_templ[j * 3], y = A.joint_templ[j * 3 + 1], z = A.joint_templ[j * 3 + 2];
        for (std::size_t c = 0; c < kIdentityCount; ++c) {
            const float k = at(p.identity, c);
            if (k == 0.0f || !std::isfinite(k)) continue;
            const float* b = A.joint_basis.data() + (c * kJointCount + j) * 3;
            x += double(k) * b[0], y += double(k) * b[1], z += double(k) * b[2];
        }
        joints[j] = {float(x), float(y), float(z)};
    }
}

bool posed(const Params& p) {
    if (p.translation != Vec3{}) return true;
    for (const Vec3& r : p.rotation)
        if (r != Vec3{}) return true;
    return false;
}

// GNM's linear blend skinning (gnm_common.joint_transforms_world + apply_linear_blend_skinning).
void skin(const Params& p, const std::array<Vec3, kJointCount>& joints, std::vector<Vec3>& verts) {
    const Asset& A = asset();
    std::array<Mat3, kJointCount> R{};
    std::array<Vec3, kJointCount> T{};
    for (std::size_t j = 0; j < kJointCount; ++j) {
        const Mat3 local = rodrigues(p.rotation[j]);
        const int parent = A.parents[j];
        if (parent < 0) {
            R[j] = local;
            T[j] = joints[j] + p.translation;
        } else {
            const auto pj = std::size_t(parent);
            R[j] = R[pj] * local;
            T[j] = R[pj] * (joints[j] - joints[pj]) + T[pj];
        }
    }
    std::array<Vec3, kJointCount> bind{};
    for (std::size_t j = 0; j < kJointCount; ++j) bind[j] = T[j] - R[j] * joints[j];
    for (std::size_t v = 0; v < verts.size(); ++v) {
        Vec3 out{};
        for (std::size_t j = 0; j < kJointCount; ++j) {
            const float w = A.weights[v * kJointCount + j];
            if (w != 0.0f) out += (R[j] * verts[v] + bind[j]) * w;
        }
        verts[v] = out;
    }
}

void compute_normals(const std::vector<Vec3>& pos, std::span<const std::uint32_t> idx, std::vector<Vec3>& nrm) {
    nrm.assign(pos.size(), Vec3{});
    for (std::size_t t = 0; t + 2 < idx.size(); t += 3) {
        const Vec3 a = pos[idx[t]], b = pos[idx[t + 1]], c = pos[idx[t + 2]];
        const Vec3 f = math::cross(b - a, c - a); // area-weighted
        nrm[idx[t]] += f, nrm[idx[t + 1]] += f, nrm[idx[t + 2]] += f;
    }
    // Render vertices split from one source vertex share its normal (no hard edges at UV seams).
    const Asset& A = asset();
    std::vector<Vec3> src(A.info.source_vertices, Vec3{});
    for (std::size_t v = 0; v < nrm.size(); ++v) src[A.render_src[v]] += nrm[v];
    for (std::size_t v = 0; v < nrm.size(); ++v) {
        const Vec3 s = src[A.render_src[v]];
        const float l = math::length(s);
        nrm[v] = l > 0 ? s / l : Vec3{0, 0, 1};
    }
}

std::vector<Vec3> to_render(const std::vector<Vec3>& src) {
    const Asset& A = asset();
    std::vector<Vec3> out(A.render_src.size());
    for (std::size_t v = 0; v < out.size(); ++v) out[v] = src[A.render_src[v]];
    return out;
}

// "browLowerer_L" -> "brow_lowerer_l", "lipFunneler_LB" -> "lip_funneler_lb".
std::string snake(std::string_view camel) {
    std::string s;
    for (std::size_t i = 0; i < camel.size(); ++i) {
        const char c = camel[i];
        const bool upper = c >= 'A' && c <= 'Z';
        if (upper && i > 0 && camel[i - 1] >= 'a' && camel[i - 1] <= 'z') s.push_back('_');
        s.push_back(upper ? char(c - 'A' + 'a') : c);
    }
    return s;
}

int facs_to_gnm(std::string_view mhr_name) {
    const std::string s = snake(mhr_name);
    int i = expression_index(s);
    if (i >= 0) return i;
    const auto cut = s.rfind('_'); // MHR's four lipsToward_* quadrants are one GNM shape
    return cut == std::string::npos ? -1 : expression_index(std::string_view(s).substr(0, cut));
}

// GNM expression weights of one ARKit shape at weight 1 (max over duplicate terms).
std::vector<float> recipe_weights(std::string_view arkit) {
    std::vector<float> w(kExpressionCount, 0.0f);
    for (const mimic::ArkitTerm& t : mimic::arkit_recipe(arkit)) {
        const int g = facs_to_gnm(t.facs);
        if (g >= 0) w[std::size_t(g)] = std::max(w[std::size_t(g)], t.weight);
    }
    return w;
}

Vec3 rotate_axis(Vec3 v, Vec3 k, float a) {
    return v * std::cos(a) + math::cross(k, v) * std::sin(a) + k * (math::dot(k, v) * (1 - std::cos(a)));
}

} // namespace

const Info& info() { return asset().info; }
std::span<const std::string> identity_names() { return asset().identity_names; }
std::span<const std::string> expression_names() { return asset().expression_names; }
std::span<const std::string> joint_names() { return asset().joint_names; }
std::span<const int> joint_parents() { return asset().parents; }
std::span<const std::uint32_t> render_to_source() { return asset().render_src; }

int facs_index(std::string_view mhr_facs_name) noexcept {
    try {
        return facs_to_gnm(mhr_facs_name);
    } catch (...) {
        return -1;
    }
}

int expression_index(std::string_view facs_name) noexcept {
    try {
        const auto& n = asset().expression_names;
        for (std::size_t i = 0; i < n.size(); ++i)
            if (n[i] == facs_name) return int(i);
    } catch (...) {
    }
    return -1;
}

int identity_index(std::string_view name) noexcept {
    try {
        const auto& n = asset().identity_names;
        for (std::size_t i = 0; i < n.size(); ++i)
            if (n[i] == name) return int(i);
    } catch (...) {
    }
    return -1;
}

std::vector<Vec3> evaluate(const Params& params) {
    std::vector<Vec3> verts;
    std::array<Vec3, kJointCount> joints{};
    rest_pose(params, verts, joints);
    if (posed(params)) skin(params, joints, verts);
    return verts;
}

std::array<Vec3, kJointCount> rest_joints(std::span<const float> identity) {
    const Asset& A = asset();
    std::array<Vec3, kJointCount> joints{};
    for (std::size_t j = 0; j < kJointCount; ++j) {
        double x = A.joint_templ[j * 3], y = A.joint_templ[j * 3 + 1], z = A.joint_templ[j * 3 + 2];
        for (std::size_t c = 0; c < kIdentityCount; ++c) {
            const float k = at(identity, c);
            if (k == 0.0f || !std::isfinite(k)) continue;
            const float* b = A.joint_basis.data() + (c * kJointCount + j) * 3;
            x += double(k) * b[0], y += double(k) * b[1], z += double(k) * b[2];
        }
        joints[j] = {float(x), float(y), float(z)};
    }
    return joints;
}

Head generate(const Params& params) {
    const Asset& A = asset();
    Head h;
    h.params = params;
    std::vector<Vec3> verts;
    rest_pose(params, verts, h.joints);
    if (posed(params)) skin(params, h.joints, verts);
    h.positions = to_render(verts);
    h.indices = A.indices;
    compute_normals(h.positions, h.indices, h.normals);
    h.uvs.resize(A.render_src.size());
    for (std::size_t v = 0; v < h.uvs.size(); ++v) h.uvs[v] = {A.uv[v * 2], A.uv[v * 2 + 1]};
    h.components = A.components;
    h.skin_weights.resize(A.render_src.size());
    for (std::size_t v = 0; v < h.skin_weights.size(); ++v)
        for (std::size_t j = 0; j < kJointCount; ++j) h.skin_weights[v][j] = A.weights[A.render_src[v] * kJointCount + j];
    return h;
}

std::vector<float> expression_from_arkit(std::span<const std::string_view> names, std::span<const float> weights) {
    std::vector<float> out(kExpressionCount, 0.0f);
    for (std::size_t i = 0; i < names.size() && i < weights.size(); ++i) {
        if (weights[i] == 0.0f) continue;
        const std::vector<float> r = recipe_weights(names[i]);
        for (std::size_t e = 0; e < kExpressionCount; ++e) out[e] += r[e] * weights[i];
    }
    return out;
}

std::vector<Expression> arkit_expressions(const Head& head) {
    const Asset& A = asset();
    Params rest;
    rest.identity = head.params.identity;
    std::vector<Vec3> base_src;
    std::array<Vec3, kJointCount> joints{};
    rest_pose(rest, base_src, joints);
    const std::vector<Vec3> base = to_render(base_src);
    std::vector<Vec3> base_n;
    compute_normals(base, A.indices, base_n);

    // Render vertices of each eyeball, for the eye-look turns.
    std::array<std::vector<std::uint32_t>, 2> eye_verts;
    for (const Component& c : A.components) {
        const int side = c.name == "left_eye" ? 0 : c.name == "right_eye" ? 1 : -1;
        if (side < 0) continue;
        std::vector<std::uint32_t>& ev = eye_verts[std::size_t(side)];
        for (std::uint32_t i = c.first_index; i < c.first_index + c.index_count; ++i) ev.push_back(A.indices[i]);
        std::sort(ev.begin(), ev.end());
        ev.erase(std::unique(ev.begin(), ev.end()), ev.end());
    }
    const int eye_joint[2] = {2, 3}; // Eye.L, Eye.R
    constexpr float deg = 3.14159265f / 180.0f;

    std::vector<Expression> out;
    const auto names = anatomy::expression_names();
    out.reserve(names.size());
    std::vector<Vec3> pos(base.size()), nrm;
    for (const std::string_view name : names) {
        Expression x;
        x.name = name;
        const std::vector<float> w = recipe_weights(name);
        pos = base;
        for (std::size_t e = 0; e < kExpressionCount; ++e) {
            if (w[e] == 0.0f) continue;
            const Shape& s = A.shapes[e];
            const float f = w[e] * s.scale;
            // Source deltas reach every render vertex split from that source vertex.
            std::vector<Vec3> d(A.info.source_vertices, Vec3{});
            for (std::size_t i = 0; i < s.index.size(); ++i)
                d[s.index[i]] = Vec3{float(s.delta[i * 3]), float(s.delta[i * 3 + 1]), float(s.delta[i * 3 + 2])} * f;
            for (std::size_t r = 0; r < pos.size(); ++r) pos[r] += d[A.render_src[r]];
        }
        if (name.starts_with("eyeLook")) {
            const int side = name.ends_with("Left") ? 0 : 1;
            const float out_x = side == 0 ? 1.0f : -1.0f; // away from the nose
            Vec3 axis;
            float angle;
            if (name.find("Up") != std::string_view::npos) axis = {-1, 0, 0}, angle = 22 * deg;
            else if (name.find("Down") != std::string_view::npos) axis = {1, 0, 0}, angle = 25 * deg;
            else if (name.find("Out") != std::string_view::npos) axis = {0, out_x, 0}, angle = 28 * deg;
            else axis = {0, -out_x, 0}, angle = 28 * deg;
            const Vec3 pivot = joints[std::size_t(eye_joint[side])];
            for (const std::uint32_t v : eye_verts[std::size_t(side)]) pos[v] = pivot + rotate_axis(pos[v] - pivot, axis, angle);
        }
        compute_normals(pos, A.indices, nrm);
        for (std::uint32_t v = 0; v < pos.size(); ++v) {
            const Vec3 dp = pos[v] - base[v], dn = nrm[v] - base_n[v];
            if (math::length(dp) > 1e-7f || math::length(dn) > 1e-4f) {
                x.indices.push_back(v);
                x.position_deltas.push_back(dp);
                x.normal_deltas.push_back(dn);
            }
        }
        out.push_back(std::move(x));
    }
    return out;
}

std::vector<std::string> validate(const Head& head) {
    std::vector<std::string> issues;
    const std::size_t n = head.positions.size();
    if (head.normals.size() != n || head.uvs.size() != n || head.skin_weights.size() != n)
        issues.push_back("per-vertex arrays differ in length");
    for (std::size_t v = 0; v < n; ++v) {
        const Vec3 p = head.positions[v];
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) {
            issues.push_back("non-finite position at vertex " + std::to_string(v));
            break;
        }
    }
    for (const std::uint32_t i : head.indices)
        if (i >= n) {
            issues.push_back("index out of range");
            break;
        }
    if (head.indices.size() % 3) issues.push_back("index count is not a multiple of 3");
    for (std::size_t v = 0; v < head.skin_weights.size(); ++v) {
        float s = 0;
        for (const float w : head.skin_weights[v]) s += w;
        if (std::abs(s - 1.0f) > 1e-3f) {
            issues.push_back("skin weights of vertex " + std::to_string(v) + " sum to " + std::to_string(s));
            break;
        }
    }
    std::uint64_t covered = 0;
    for (const Component& c : head.components) {
        if (std::uint64_t(c.first_index) + c.index_count > head.indices.size()) issues.push_back("component " + c.name + " out of range");
        covered += c.index_count;
    }
    if (covered != head.indices.size()) issues.push_back("components do not cover every triangle");
    return issues;
}

// ------------------------------------------------------------------------------------- GLB ----

namespace {

struct Bin {
    std::vector<std::uint8_t> bytes;
    std::string views;
    int view_count{0};
    int add(const void* data, std::size_t size, int target = 0) {
        while (bytes.size() % 4) bytes.push_back(0);
        const std::size_t off = bytes.size();
        bytes.insert(bytes.end(), static_cast<const std::uint8_t*>(data), static_cast<const std::uint8_t*>(data) + size);
        if (view_count) views += ",";
        views += "{\"buffer\":0,\"byteOffset\":" + std::to_string(off) + ",\"byteLength\":" + std::to_string(size);
        if (target) views += ",\"target\":" + std::to_string(target);
        views += "}";
        return view_count++;
    }
};

std::string num(float f) {
    if (!std::isfinite(f)) f = 0;
    char b[32];
    std::snprintf(b, sizeof b, "%.9g", double(f));
    return b;
}

std::string vec(const Vec3& v) { return "[" + num(v.x) + "," + num(v.y) + "," + num(v.z) + "]"; }

std::string escape(std::string_view s) {
    std::string o;
    for (const char c : s) {
        if (c == '"' || c == '\\') o.push_back('\\');
        if (static_cast<unsigned char>(c) >= 0x20) o.push_back(c);
    }
    return o;
}

struct Accessors {
    std::string json;
    int count{0};
    int add(const std::string& body) {
        if (count) json += ",";
        json += "{" + body + "}";
        return count++;
    }
};

void bounds(std::span<const Vec3> v, Vec3& lo, Vec3& hi) {
    lo = Vec3{1e30f}, hi = Vec3{-1e30f};
    for (const Vec3& p : v) lo = math::min(lo, p), hi = math::max(hi, p);
    if (v.empty()) lo = hi = Vec3{};
}

} // namespace

std::vector<std::uint8_t> write_glb(const Head& head, std::span<const Expression> shapes, std::string_view name) {
    const std::size_t n = head.positions.size();
    Bin bin;
    Accessors acc;
    Vec3 lo, hi;
    bounds(head.positions, lo, hi);
    const std::string cnt = ",\"count\":" + std::to_string(n);
    const int a_pos = acc.add("\"bufferView\":" + std::to_string(bin.add(head.positions.data(), n * 12, 34962)) +
                              ",\"componentType\":5126" + cnt + ",\"type\":\"VEC3\",\"min\":" + vec(lo) + ",\"max\":" + vec(hi));
    const int a_nrm = acc.add("\"bufferView\":" + std::to_string(bin.add(head.normals.data(), n * 12, 34962)) +
                              ",\"componentType\":5126" + cnt + ",\"type\":\"VEC3\"");
    const int a_uv = acc.add("\"bufferView\":" + std::to_string(bin.add(head.uvs.data(), n * 8, 34962)) +
                             ",\"componentType\":5126" + cnt + ",\"type\":\"VEC2\"");
    std::vector<std::uint8_t> jidx(n * 4);
    for (std::size_t v = 0; v < n; ++v)
        for (std::size_t j = 0; j < 4; ++j) jidx[v * 4 + j] = std::uint8_t(j);
    const int a_j = acc.add("\"bufferView\":" + std::to_string(bin.add(jidx.data(), jidx.size(), 34962)) +
                            ",\"componentType\":5121" + cnt + ",\"type\":\"VEC4\"");
    const int a_w = acc.add("\"bufferView\":" + std::to_string(bin.add(head.skin_weights.data(), n * 16, 34962)) +
                            ",\"componentType\":5126" + cnt + ",\"type\":\"VEC4\"");

    // Inverse bind matrices: the rest skeleton has identity rotations, so each is a translation.
    std::vector<float> ibm(kJointCount * 16, 0.0f);
    for (std::size_t j = 0; j < kJointCount; ++j) {
        float* m = ibm.data() + j * 16;
        m[0] = m[5] = m[10] = m[15] = 1;
        m[12] = -head.joints[j].x, m[13] = -head.joints[j].y, m[14] = -head.joints[j].z;
    }
    const int a_ibm = acc.add("\"bufferView\":" + std::to_string(bin.add(ibm.data(), ibm.size() * 4)) +
                              ",\"componentType\":5126,\"count\":4,\"type\":\"MAT4\"");

    // Morph targets as sparse accessors: only the vertices a shape moves are stored.
    std::string targets;
    std::string target_names;
    std::size_t target_count = 0;
    for (const Expression& x : shapes) {
        if (x.indices.empty()) continue;
        const std::size_t k = x.indices.size();
        const int vi = bin.add(x.indices.data(), k * 4);
        const int vp = bin.add(x.position_deltas.data(), k * 12);
        Vec3 dlo, dhi;
        bounds(x.position_deltas, dlo, dhi);
        dlo = math::min(dlo, Vec3{}), dhi = math::max(dhi, Vec3{});
        const std::string sparse = ",\"sparse\":{\"count\":" + std::to_string(k) + ",\"indices\":{\"bufferView\":" +
                                   std::to_string(vi) + ",\"componentType\":5125},\"values\":{\"bufferView\":";
        const int tp = acc.add("\"componentType\":5126" + cnt + ",\"type\":\"VEC3\",\"min\":" + vec(dlo) + ",\"max\":" +
                               vec(dhi) + sparse + std::to_string(vp) + "}}");
        std::string t = "{\"POSITION\":" + std::to_string(tp);
        if (x.normal_deltas.size() == k) {
            const int vn = bin.add(x.normal_deltas.data(), k * 12);
            const int tn = acc.add("\"componentType\":5126" + cnt + ",\"type\":\"VEC3\"" + sparse + std::to_string(vn) + "}}");
            t += ",\"NORMAL\":" + std::to_string(tn);
        }
        t += "}";
        targets += (target_count ? "," : "") + t;
        target_names += std::string(target_count ? "," : "") + "\"" + escape(x.name) + "\"";
        ++target_count;
    }

    // One primitive per component, all sharing the vertex data and the targets.
    struct Look {
        std::string_view prefix;
        std::array<float, 4> color;
        float roughness;
    };
    constexpr Look kLooks[] = {{"skin", {0.72f, 0.55f, 0.47f, 1}, 0.55f},
                               {"left_eye", {0.92f, 0.92f, 0.90f, 1}, 0.15f},
                               {"right_eye", {0.92f, 0.92f, 0.90f, 1}, 0.15f},
                               {"upper_teeth", {0.90f, 0.86f, 0.78f, 1}, 0.35f},
                               {"lower_teeth", {0.90f, 0.86f, 0.78f, 1}, 0.35f},
                               {"tongue", {0.70f, 0.32f, 0.32f, 1}, 0.45f}};
    std::string prims, materials;
    for (std::size_t c = 0; c < head.components.size(); ++c) {
        const Component& k = head.components[c];
        const int vi = bin.add(head.indices.data() + k.first_index, std::size_t(k.index_count) * 4, 34963);
        const int ai = acc.add("\"bufferView\":" + std::to_string(vi) + ",\"componentType\":5125,\"count\":" +
                               std::to_string(k.index_count) + ",\"type\":\"SCALAR\"");
        Look look{"", {0.8f, 0.8f, 0.8f, 1}, 0.5f};
        for (const Look& l : kLooks)
            if (k.name.starts_with(l.prefix)) look = l;
        if (c) materials += ",", prims += ",";
        materials += "{\"name\":\"" + escape(k.name) + "\",\"pbrMetallicRoughness\":{\"baseColorFactor\":[" + num(look.color[0]) +
                     "," + num(look.color[1]) + "," + num(look.color[2]) + "," + num(look.color[3]) +
                     "],\"metallicFactor\":0,\"roughnessFactor\":" + num(look.roughness) + "}}";
        prims += "{\"attributes\":{\"POSITION\":" + std::to_string(a_pos) + ",\"NORMAL\":" + std::to_string(a_nrm) +
                 ",\"TEXCOORD_0\":" + std::to_string(a_uv) + ",\"JOINTS_0\":" + std::to_string(a_j) +
                 ",\"WEIGHTS_0\":" + std::to_string(a_w) + "},\"indices\":" + std::to_string(ai) +
                 ",\"material\":" + std::to_string(c);
        if (target_count) prims += ",\"targets\":[" + targets + "]";
        prims += "}";
    }

    // Nodes 0..3: joints (local translations, children by parent); node 4: the skinned mesh.
    const auto parents = joint_parents();
    const auto jnames = joint_names();
    std::string nodes;
    for (std::size_t j = 0; j < kJointCount; ++j) {
        const int p = parents[j];
        const Vec3 local = p < 0 ? head.joints[j] : head.joints[j] - head.joints[std::size_t(p)];
        std::string children;
        for (std::size_t c = 0; c < kJointCount; ++c)
            if (parents[c] == int(j)) children += (children.empty() ? "" : ",") + std::to_string(c);
        nodes += "{\"name\":\"" + escape(jnames[j]) + "\",\"translation\":" + vec(local);
        if (!children.empty()) nodes += ",\"children\":[" + children + "]";
        nodes += "},";
    }
    nodes += "{\"name\":\"" + escape(name) + "\",\"mesh\":0,\"skin\":0}";
    std::string json = "{\"asset\":{\"version\":\"2.0\",\"generator\":\"Gamut GNM Head (ADR-1138); GNM v4.0 by Google, Apache-2.0\"},"
                       "\"scene\":0,\"scenes\":[{\"nodes\":[0,4]}],\"nodes\":[" + nodes +
                       "],\"skins\":[{\"joints\":[0,1,2,3],\"skeleton\":0,\"inverseBindMatrices\":" + std::to_string(a_ibm) +
                       "}],\"meshes\":[{\"name\":\"" + escape(name) + "\",\"primitives\":[" + prims + "]";
    if (target_count) json += ",\"weights\":[" + [&] {
        std::string z;
        for (std::size_t i = 0; i < target_count; ++i) z += i ? ",0" : "0";
        return z;
    }() + "],\"extras\":{\"targetNames\":[" + target_names + "]}";
    json += "}],\"materials\":[" + materials + "],\"accessors\":[" + acc.json + "],\"bufferViews\":[" + bin.views +
            "],\"buffers\":[{\"byteLength\":" + std::to_string(bin.bytes.size()) + "}]}";
    while (json.size() % 4) json.push_back(' ');
    while (bin.bytes.size() % 4) bin.bytes.push_back(0);

    const std::uint32_t total = 12 + 8 + std::uint32_t(json.size()) + 8 + std::uint32_t(bin.bytes.size());
    // Sized up front: one allocation, and GCC 15's -Wstringop-overflow no longer misreads the
    // first push_back into an empty vector.
    std::vector<std::uint8_t> out;
    out.reserve(total);
    const auto u32 = [&](std::uint32_t v) {
        const std::uint8_t b[4] = {std::uint8_t(v), std::uint8_t(v >> 8), std::uint8_t(v >> 16), std::uint8_t(v >> 24)};
        out.insert(out.end(), b, b + 4);
    };
    u32(0x46546C67), u32(2), u32(total);
    u32(std::uint32_t(json.size())), u32(0x4E4F534A);
    out.insert(out.end(), json.begin(), json.end());
    u32(std::uint32_t(bin.bytes.size())), u32(0x004E4942);
    out.insert(out.end(), bin.bytes.begin(), bin.bytes.end());
    return out;
}

// ---- Full identity space, mirror, landmarks, groups (ADR-2630) ------------------------------

std::span<const std::uint32_t> head_variant_index() { return asset().head_variant_index; }

std::vector<float> identity_from_head_variant(std::span<const float> head_order) {
    const Asset& A = asset();
    std::vector<float> out(kIdentityCount, 0.0f);
    for (std::size_t i = 0; i < kIdentityCount; ++i) out[i] = at(head_order, A.head_variant_index[i]);
    return out;
}

std::vector<float> identity_to_head_variant(std::span<const float> identity) {
    const Asset& A = asset();
    std::vector<float> out(kIdentityCount, 0.0f);
    for (std::size_t i = 0; i < kIdentityCount; ++i) out[A.head_variant_index[i]] = at(identity, i);
    return out;
}

std::vector<float> mirror_identity(std::span<const float> identity) {
    const Asset& A = asset();
    std::vector<float> out(kIdentityCount, 0.0f);
    if (A.id_mirror.empty()) return std::vector<float>(identity.begin(), identity.end());
    for (std::size_t j = 0; j < kIdentityCount; ++j) {
        const float c = at(identity, j);
        if (c == 0.0f || !std::isfinite(c)) continue;
        for (std::size_t i = 0; i < kIdentityCount; ++i) out[i] += A.id_mirror[i * kIdentityCount + j] * c;
    }
    return out;
}

std::vector<float> symmetrize_identity(std::span<const float> identity) {
    std::vector<float> m = mirror_identity(identity);
    for (std::size_t i = 0; i < m.size(); ++i) m[i] = 0.5f * (m[i] + at(identity, i));
    return m;
}

std::span<const std::uint32_t> mirror_indices() { return asset().mirror; }

double mirror_identity_residual(std::span<const float> identity) {
    const Asset& A = asset();
    Params p, q;
    p.identity.assign(identity.begin(), identity.end());
    q.identity = mirror_identity(identity);
    std::vector<Vec3> a, b;
    std::array<Vec3, kJointCount> j{};
    rest_pose(p, a, j);
    rest_pose(q, b, j);
    // Offsets from the template, so the template's own small asymmetry does not count.
    double sum = 0;
    const std::size_t n = A.info.source_vertices;
    for (std::size_t v = 0; v < n; ++v) {
        const std::size_t m = A.mirror[v];
        const Vec3 da{a[m].x - A.templ[m * 3], a[m].y - A.templ[m * 3 + 1], a[m].z - A.templ[m * 3 + 2]};
        const Vec3 mirrored{-da.x, da.y, da.z};
        const Vec3 db{b[v].x - A.templ[v * 3], b[v].y - A.templ[v * 3 + 1], b[v].z - A.templ[v * 3 + 2]};
        const Vec3 e = mirrored - db;
        sum += double(math::dot(e, e));
    }
    return std::sqrt(sum / double(n));
}

namespace {

std::string mirror_name(const std::string& n) {
    const auto swap_tail = [&](std::string_view from, std::string_view to) -> std::string {
        return n.substr(0, n.size() - from.size()) + std::string(to);
    };
    const auto ends = [&](std::string_view t) { return n.size() >= t.size() && n.compare(n.size() - t.size(), t.size(), t) == 0; };
    std::string s = n;
    // Look directions swap with the side: the left eye looking left mirrors to the right eye
    // looking right.
    const auto swap_word = [](std::string& str, std::string_view a, std::string_view b) {
        const auto pa = str.find(a);
        if (pa != std::string::npos) {
            str.replace(pa, a.size(), b);
            return true;
        }
        const auto pb = str.find(b);
        if (pb != std::string::npos) {
            str.replace(pb, b.size(), a);
            return true;
        }
        return false;
    };
    if (ends("_l")) s = swap_tail("_l", "_r");
    else if (ends("_r")) s = swap_tail("_r", "_l");
    else if (ends("_lb")) s = swap_tail("_lb", "_rb");
    else if (ends("_rb")) s = swap_tail("_rb", "_lb");
    else if (ends("_lt")) s = swap_tail("_lt", "_rt");
    else if (ends("_rt")) s = swap_tail("_rt", "_lt");
    if (s.find("look_left") != std::string::npos || s.find("look_right") != std::string::npos)
        swap_word(s, "look_left", "look_right");
    else if (s.starts_with("jaw_sideways_") || s.starts_with("mouth_") || s.starts_with("tongue_"))
        swap_word(s, "_left", "_right");
    return s;
}

const std::vector<int>& expression_mirror_table() {
    static const std::vector<int> t = [] {
        std::vector<int> m(kExpressionCount);
        for (std::size_t e = 0; e < kExpressionCount; ++e) {
            const int k = expression_index(mirror_name(asset().expression_names[e]));
            m[e] = k >= 0 ? k : int(e);
        }
        return m;
    }();
    return t;
}

bool bit(const std::vector<std::uint8_t>& bits, std::uint32_t v) {
    return v / 8 < bits.size() && ((bits[v / 8] >> (v % 8)) & 1u) != 0;
}

int group_of(std::string_view name) {
    const auto& g = asset().group_names;
    for (std::size_t i = 0; i < g.size(); ++i)
        if (g[i] == name) return int(i);
    return -1;
}

} // namespace

std::span<const int> expression_mirror() { return expression_mirror_table(); }

std::vector<float> mirror_expression(std::span<const float> expression) {
    const auto& m = expression_mirror_table();
    std::vector<float> out(kExpressionCount, 0.0f);
    for (std::size_t e = 0; e < kExpressionCount; ++e) out[std::size_t(m[e])] = at(expression, e);
    return out;
}

std::span<const Landmark> landmark_definitions() { return asset().landmarks; }

std::vector<Vec3> landmarks(std::span<const Vec3> source_vertices) {
    const Asset& A = asset();
    std::vector<Vec3> out;
    out.reserve(A.landmarks.size());
    for (const Landmark& l : A.landmarks) {
        Vec3 p{};
        for (int k = 0; k < 3; ++k) {
            const std::uint32_t v = l.vertex[std::size_t(k)];
            if (v < source_vertices.size()) p += source_vertices[v] * l.weight[std::size_t(k)];
        }
        out.push_back(p);
    }
    return out;
}

std::span<const std::string> group_names() { return asset().group_names; }

std::vector<std::uint32_t> group_vertices(std::string_view name) {
    std::vector<std::uint32_t> out;
    const int g = group_of(name);
    if (g < 0) return out;
    const auto& bits = asset().group_bits[std::size_t(g)];
    for (std::uint32_t v = 0; v < asset().info.source_vertices; ++v)
        if (bit(bits, v)) out.push_back(v);
    return out;
}

bool in_group(std::string_view name, std::uint32_t source_vertex) {
    const int g = group_of(name);
    return g >= 0 && bit(asset().group_bits[std::size_t(g)], source_vertex);
}

namespace {

struct RegionTable {
    std::vector<std::string> names;             // region labels
    std::vector<int> region_of;                 // per source vertex, -1 when not skin
    std::vector<std::vector<RegionShare>> share; // per identity component
    std::vector<float> reach;
};

const RegionTable& region_table() {
    static const RegionTable T = [] {
        const Asset& A = asset();
        RegionTable t;
        const std::size_t n = A.info.source_vertices;
        t.region_of.assign(n, -1);
        const int skin = group_of("skin");
        for (std::size_t g = 0; g < A.group_names.size(); ++g) {
            const std::string& nm = A.group_names[g];
            if (!nm.ends_with("_region")) continue;
            const int r = int(t.names.size());
            t.names.push_back(nm.substr(0, nm.size() - 7));
            for (std::uint32_t v = 0; v < n; ++v)
                if (bit(A.group_bits[g], v) && t.region_of[v] < 0) t.region_of[v] = r;
        }
        const int rest = int(t.names.size());
        t.names.push_back("cranium_and_neck");
        for (std::uint32_t v = 0; v < n; ++v)
            if (t.region_of[v] < 0 && skin >= 0 && bit(A.group_bits[std::size_t(skin)], v)) t.region_of[v] = rest;
        t.share.resize(kIdentityCount);
        t.reach.assign(kIdentityCount, 0.0f);
        for (std::size_t c = 0; c < kIdentityCount; ++c) {
            std::vector<double> e(t.names.size(), 0.0);
            const IdShape& S = A.id[c];
            const std::size_t m = S.index.empty() ? n : S.index.size();
            double total = 0;
            float far = 0;
            for (std::size_t i = 0; i < m; ++i) {
                const std::size_t v = S.index.empty() ? i : S.index[i];
                const int r = t.region_of[v];
                if (r < 0) continue;
                const double x = S.scale[0] * S.q[i * 3], y = S.scale[1] * S.q[i * 3 + 1], z = S.scale[2] * S.q[i * 3 + 2];
                const double d2 = x * x + y * y + z * z;
                e[std::size_t(r)] += d2;
                total += d2;
                far = std::max(far, float(std::sqrt(d2)));
            }
            t.reach[c] = far;
            if (total <= 0) continue;
            for (std::size_t r = 0; r < e.size(); ++r)
                if (e[r] > 0) t.share[c].push_back({t.names[r], float(e[r] / total)});
            std::sort(t.share[c].begin(), t.share[c].end(), [](const RegionShare& a, const RegionShare& b) { return a.share > b.share; });
        }
        return t;
    }();
    return T;
}

} // namespace

std::vector<RegionShare> identity_regions(std::size_t component) {
    if (component >= kIdentityCount) return {};
    return region_table().share[component];
}

float identity_reach(std::size_t component) {
    return component < kIdentityCount ? region_table().reach[component] : 0.0f;
}

// ---- PCA expressions <-> FACS ---------------------------------------------------------------

std::span<const std::string> pca_expression_names() { return asset().pca_names; }

FacsFromPca facs_from_pca(std::span<const float> pca, const FacsFromPcaOptions& o) {
    const Asset& A = asset();
    const std::size_t ne = kExpressionCount, np = A.npca;
    FacsFromPca out;
    out.weights.assign(ne, 0.0f);
    if (np == 0) return out;
    std::vector<double> h(ne, 0.0), w(ne, 0.0);
    std::vector<double> p(np, 0.0);
    for (std::size_t k = 0; k < np; ++k) {
        const float v = at(pca, k);
        p[k] = std::isfinite(v) ? double(v) : 0.0;
    }
    for (std::size_t j = 0; j < ne; ++j) {
        double s = 0;
        for (std::size_t k = 0; k < np; ++k) s += double(A.cross[j * np + k]) * p[k];
        h[j] = s;
    }
    const double lo = std::min(o.min_weight, o.max_weight), hi = std::max(o.min_weight, o.max_weight);
    for (std::size_t j = 0; j < ne && j < o.warm_start.size(); ++j)
        if (std::isfinite(o.warm_start[j])) w[j] = std::clamp(double(o.warm_start[j]), lo, hi);
    // Projected Gauss-Seidel on min |O w - P p|^2 subject to lo <= w <= hi. The Gram matrix is
    // symmetric positive definite, so each sweep does not increase the objective.
    for (int it = 0; it < std::max(1, o.iterations); ++it) {
        double change = 0;
        for (std::size_t j = 0; j < ne; ++j) {
            const double gjj = A.gram[j * ne + j];
            if (gjj <= 0) continue;
            double r = h[j];
            for (std::size_t k = 0; k < ne; ++k)
                if (k != j) r -= double(A.gram[j * ne + k]) * w[k];
            const double nw = std::clamp(r / gjj, lo, hi);
            change = std::max(change, std::abs(nw - w[j]));
            w[j] = nw;
        }
        if (change < 1e-6) break;
    }
    for (std::size_t j = 0; j < ne; ++j) out.weights[j] = float(w[j]);
    out.residual_m = facs_pca_residual(out.weights, pca);
    return out;
}

double facs_pca_residual(std::span<const float> facs, std::span<const float> pca) {
    const Asset& A = asset();
    const std::size_t ne = kExpressionCount, np = A.npca;
    if (np == 0 || A.mask_vertices == 0) return 0.0;
    std::vector<double> p(np, 0.0), w(ne, 0.0);
    for (std::size_t k = 0; k < np; ++k) {
        const float v = at(pca, k);
        p[k] = std::isfinite(v) ? double(v) : 0.0;
    }
    for (std::size_t j = 0; j < ne; ++j) {
        const float v = at(facs, j);
        w[j] = std::isfinite(v) ? double(v) : 0.0;
    }
    // |O w - P p|^2 = w'Gw - 2 w'(O'P p) + p'Qp over the masked vertices (G, O'P, Q = P'P baked).
    double wgw = 0, wh = 0, pqp = 0;
    for (std::size_t j = 0; j < ne; ++j) {
        double h = 0;
        for (std::size_t k = 0; k < np; ++k) h += double(A.cross[j * np + k]) * p[k];
        wh += w[j] * h;
        for (std::size_t k = 0; k < ne; ++k) wgw += w[j] * double(A.gram[j * ne + k]) * w[k];
    }
    for (std::size_t a = 0; a < np; ++a) {
        if (p[a] == 0.0) continue;
        double s = 0;
        for (std::size_t b = 0; b < np; ++b) s += double(A.pgram[a * np + b]) * p[b];
        pqp += p[a] * s;
    }
    return std::sqrt(std::max(0.0, wgw - 2 * wh + pqp) / double(A.mask_vertices));
}

std::vector<float> pca_from_facs(std::span<const float> facs) {
    const Asset& A = asset();
    std::vector<float> out(A.npca, 0.0f);
    for (std::size_t k = 0; k < A.npca; ++k) {
        double s = 0;
        for (std::size_t j = 0; j < kExpressionCount; ++j) s += double(A.o2p[k * kExpressionCount + j]) * at(facs, j);
        out[k] = float(s);
    }
    return out;
}

// ---- Semantic sampler -----------------------------------------------------------------------

namespace {

std::vector<float> run_decoder(const Decoder& d, std::span<const float> latent, std::span<const float> condition) {
    if (d.layers.empty()) throw std::runtime_error("gnm_head.bin: no semantic sampler decoder");
    std::vector<float> x(std::size_t(d.latent) + d.condition, 0.0f);
    for (std::size_t i = 0; i < d.latent; ++i) x[i] = at(latent, i);
    for (std::size_t i = 0; i < d.condition; ++i) x[d.latent + i] = at(condition, i);
    for (const Decoder::Layer& l : d.layers) {
        std::vector<double> y(l.out);
        for (std::size_t o = 0; o < l.out; ++o) y[o] = l.bias[o];
        for (std::size_t i = 0; i < l.in; ++i) {
            const double xi = x[i];
            if (xi == 0.0) continue;
            const float* row = l.kernel.data() + i * l.out;
            for (std::size_t o = 0; o < l.out; ++o) y[o] += xi * row[o];
        }
        x.resize(l.out);
        for (std::size_t o = 0; o < l.out; ++o) x[o] = float(l.relu ? std::max(0.0, y[o]) : y[o]);
    }
    return x;
}

template <std::size_t N>
std::array<float, N> normalised(const std::array<float, N>& w) {
    std::array<float, N> out{};
    double s = 0;
    for (const float v : w) s += std::isfinite(v) ? std::max(0.0f, v) : 0.0f;
    for (std::size_t i = 0; i < N; ++i) {
        const float v = std::isfinite(w[i]) ? std::max(0.0f, w[i]) : 0.0f;
        out[i] = s > 0 ? float(v / s) : 1.0f / float(N);
    }
    return out;
}

} // namespace

std::span<const std::string_view> sampler_expression_labels() noexcept {
    static constexpr std::array<std::string_view, kSamplerExpressionLabels> k = {
        "surprise",   "disgust",      "suck",   "compress_face", "stretch_face", "happy",      "squint",
        "platysma",   "blow",         "funneler", "smile_wide",  "corners_down", "pucker",     "wink_left",
        "wink_right", "mouth_left",   "mouth_right", "lips_roll_in", "snarl",    "tongue_center"};
    return k;
}

std::vector<float> sampler_latent(std::uint64_t seed) {
    const auto mix = [](std::uint64_t z) {
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    };
    // The seed is hashed into the start state so neighbouring seeds give unrelated streams (a
    // plain seed * golden-ratio start would make seed n's stream seed n+1's shifted by one draw).
    std::uint64_t st = mix(seed ^ 0x2630'5EED'0000'2630ull);
    const auto next = [&] { return double(mix(st += 0x9E3779B97F4A7C15ull) >> 11) * (1.0 / 9007199254740992.0); };
    std::vector<float> z(kSamplerLatent);
    for (std::size_t i = 0; i < z.size(); i += 2) {
        const double u = 1.0 - next(), v = next();
        const double r = std::sqrt(-2.0 * std::log(u));
        z[i] = float(r * std::cos(6.283185307179586 * v));
        if (i + 1 < z.size()) z[i + 1] = float(r * std::sin(6.283185307179586 * v));
    }
    return z;
}

std::vector<float> decode_identity(std::span<const float> latent, const IdentityCondition& c) {
    const auto g = normalised(c.gender);
    const auto e = normalised(c.ethnicity);
    const std::array<float, 6> cond{g[0], g[1], e[0], e[1], e[2], e[3]};
    const std::vector<float> head_order = run_decoder(asset().id_decoder, latent, cond);
    return identity_from_head_variant(head_order);
}

std::vector<float> sample_identity(const IdentityCondition& condition, std::uint64_t seed) {
    return decode_identity(sampler_latent(seed), condition);
}

std::vector<float> decode_pca_expression(std::span<const float> latent, std::span<const float> labels) {
    std::array<float, kSamplerExpressionLabels> w{};
    for (std::size_t i = 0; i < w.size(); ++i) w[i] = at(labels, i);
    return run_decoder(asset().ex_decoder, latent, normalised(w));
}

std::vector<float> sample_expression(std::span<const float> labels, std::uint64_t seed) {
    return facs_from_pca(decode_pca_expression(sampler_latent(seed), labels)).weights;
}

// ---- Anatomy checks -------------------------------------------------------------------------

namespace {

struct CheckData {
    std::vector<std::array<std::uint32_t, 3>> skin_tris; // source vertices
    std::array<std::vector<std::uint32_t>, 2> sclera;    // left, right sclera source vertices
    std::vector<std::uint32_t> socket;                   // skin vertices of the orbital regions
    std::vector<std::uint32_t> lips;                     // upper and lower lip skin
    std::vector<std::uint32_t> incisors_front;           // teeth vertices facing the lips
};

const CheckData& check_data() {
    static const CheckData D = [] {
        const Asset& A = asset();
        CheckData d;
        for (const Component& c : A.components) {
            if (c.name != "skin") continue;
            for (std::uint32_t i = c.first_index; i + 2 < c.first_index + c.index_count; i += 3)
                d.skin_tris.push_back({A.render_src[A.indices[i]], A.render_src[A.indices[i + 1]], A.render_src[A.indices[i + 2]]});
        }
        const std::size_t n = A.info.source_vertices;
        for (std::uint32_t v = 0; v < n; ++v) {
            if (in_group("scleras", v)) d.sclera[in_group("left_eye", v) ? 0 : 1].push_back(v);
            const bool skin = in_group("skin", v);
            if (skin && (in_group("left_orbital_region", v) || in_group("right_orbital_region", v))) d.socket.push_back(v);
            if (skin && (in_group("upper_lip", v) || in_group("lower_lip", v))) d.lips.push_back(v);
        }
        // Front teeth: teeth vertices within 12 mm of the midline, in front of the dental arch's
        // centre on the template.
        double zc = 0;
        std::vector<std::uint32_t> teeth;
        for (std::uint32_t v = 0; v < n; ++v)
            if (in_group("teeth", v)) teeth.push_back(v), zc += A.templ[v * 3 + 2];
        if (!teeth.empty()) zc /= double(teeth.size());
        for (const std::uint32_t v : teeth)
            if (std::abs(A.templ[v * 3]) < 0.012f && A.templ[v * 3 + 2] > zc) d.incisors_front.push_back(v);
        return d;
    }();
    return D;
}

} // namespace

AnatomyReport check_anatomy(std::span<const Vec3> V, std::span<const float> identity) {
    const Asset& A = asset();
    const CheckData& D = check_data();
    AnatomyReport r;
    if (V.size() != A.info.source_vertices) return r;
    Params rest;
    rest.identity.assign(identity.begin(), identity.end());
    std::vector<Vec3> R;
    std::array<Vec3, kJointCount> j{};
    rest_pose(rest, R, j);
    for (const auto& t : D.skin_tris) {
        const Vec3 n = math::cross(V[t[1]] - V[t[0]], V[t[2]] - V[t[0]]);
        const Vec3 n0 = math::cross(R[t[1]] - R[t[0]], R[t[2]] - R[t[0]]);
        const float a = math::length(n);
        if (a * 0.5f < 1e-12f) {
            ++r.degenerate_triangles;
            continue;
        }
        const float a0 = math::length(n0);
        if (a0 > 0 && math::dot(n, n0) / (a * a0) < -0.5f) ++r.flipped_triangles;
    }
    // Eyeballs: the least-squares sphere through each sclera (GNM's sclera is the front cap of a
    // sphere, 0.17 mm from it at rest, so its centroid would sit about 6 mm in front of the centre).
    float radius_sum = 0;
    int eyes = 0;
    for (const auto& sc : D.sclera) {
        if (sc.size() < 4) continue;
        // |p|^2 = 2 c.p + k, k = r^2 - |c|^2: normal equations in (c, k), about the mean for conditioning.
        Vec3 mean{};
        for (const std::uint32_t v : sc) mean += V[v];
        mean = mean / float(sc.size());
        double N[4][5] = {};
        for (const std::uint32_t v : sc) {
            const Vec3 q = V[v] - mean;
            const double row[4] = {2.0 * q.x, 2.0 * q.y, 2.0 * q.z, 1.0}, rhs = double(math::dot(q, q));
            for (int a = 0; a < 4; ++a) {
                for (int b = 0; b < 4; ++b) N[a][b] += row[a] * row[b];
                N[a][4] += row[a] * rhs;
            }
        }
        for (int a = 0; a < 4; ++a) { // Gauss-Jordan with partial pivoting
            int piv = a;
            for (int b = a + 1; b < 4; ++b)
                if (std::abs(N[b][a]) > std::abs(N[piv][a])) piv = b;
            for (int k = 0; k < 5; ++k) std::swap(N[a][k], N[piv][k]);
            if (std::abs(N[a][a]) < 1e-30) break;
            for (int b = 0; b < 4; ++b) {
                if (b == a) continue;
                const double f = N[b][a] / N[a][a];
                for (int k = a; k < 5; ++k) N[b][k] -= f * N[a][k];
            }
        }
        const Vec3 cq{float(N[0][4] / N[0][0]), float(N[1][4] / N[1][1]), float(N[2][4] / N[2][2])};
        const double k = N[3][4] / N[3][3];
        const float rad = float(std::sqrt(std::max(0.0, k + double(math::dot(cq, cq)))));
        const Vec3 c = mean + cq;
        radius_sum += rad, ++eyes;
        for (const std::uint32_t v : D.socket) {
            const Vec3 d = V[v] - c;
            const float dist = math::length(d);
            if (dist > 2.0f * rad) continue;
            // Only skin in front of the eyeball's centre counts (the socket wraps behind it).
            if (d.z <= 0) continue;
            const float depth = rad - dist;
            if (depth > 2e-4f) {
                ++r.lid_in_eye;
                r.lid_depth = std::max(r.lid_depth, depth);
            }
        }
    }
    r.eye_radius = eyes ? radius_sum / float(eyes) : 0.0f;
    // Lips behind the incisors: a lip vertex whose nearest front-tooth vertex lies in front of it.
    for (const std::uint32_t v : D.lips) {
        float best = 1e9f;
        std::uint32_t bt = 0;
        for (const std::uint32_t t : D.incisors_front) {
            const float d = math::length(V[t] - V[v]);
            if (d < best) best = d, bt = t;
        }
        if (best < 0.004f && V[bt].z > V[v].z + 5e-4f) ++r.lip_through_teeth;
    }
    return r;
}


// ---- FACS -> ARKit (ADR-2632) ---------------------------------------------------------------

namespace {

struct ArkitSystem {
    std::size_t na{0};
    std::vector<double> r;   // [ne][na] recipe matrix
    std::vector<double> h;   // [na][na] R'GR
    std::vector<double> c;   // [na][ne] R'G
    std::vector<bool> look;  // eyeLook channel
};

const ArkitSystem& arkit_system() {
    static const ArkitSystem sys = [] {
        const Asset& A = asset();
        const auto names = anatomy::expression_names();
        ArkitSystem S;
        const std::size_t ne = kExpressionCount, na = names.size();
        S.na = na;
        S.r.assign(ne * na, 0.0);
        S.look.assign(na, false);
        for (std::size_t a = 0; a < na; ++a) {
            const std::vector<float> w = recipe_weights(names[a]);
            for (std::size_t e = 0; e < ne; ++e) S.r[e * na + a] = w[e];
            S.look[a] = names[a].starts_with("eyeLook");
        }
        S.c.assign(na * ne, 0.0);
        for (std::size_t a = 0; a < na; ++a)
            for (std::size_t e = 0; e < ne; ++e) {
                double v = 0;
                for (std::size_t k = 0; k < ne; ++k) v += S.r[k * na + a] * double(A.gram[k * ne + e]);
                S.c[a * ne + e] = v;
            }
        S.h.assign(na * na, 0.0);
        for (std::size_t a = 0; a < na; ++a)
            for (std::size_t b = 0; b < na; ++b) {
                double v = 0;
                for (std::size_t e = 0; e < ne; ++e) v += S.c[a * ne + e] * S.r[e * na + b];
                S.h[a * na + b] = v;
            }
        return S;
    }();
    return sys;
}

} // namespace

ArkitFromFacs arkit_from_facs(std::span<const float> facs, std::span<const float> eye_look, int iterations,
                              std::span<const float> warm_start) {
    const Asset& A = asset();
    const ArkitSystem& S = arkit_system();
    const std::size_t ne = kExpressionCount, na = S.na;
    ArkitFromFacs out;
    out.weights.assign(na, 0.0f);
    std::vector<double> f(ne, 0.0), a(na, 0.0), g(na, 0.0);
    for (std::size_t e = 0; e < ne && e < facs.size(); ++e) f[e] = std::isfinite(facs[e]) ? double(facs[e]) : 0.0;
    for (std::size_t j = 0; j < na; ++j) {
        double v = 0;
        for (std::size_t e = 0; e < ne; ++e) v += S.c[j * ne + e] * f[e];
        g[j] = v;
    }
    // eyeLook channels are fixed inputs (set from the eye joints); the rest are solved.
    std::size_t li = 0;
    for (std::size_t j = 0; j < na; ++j) {
        if (S.look[j]) {
            const float v = li < eye_look.size() ? eye_look[li] : 0.0f;
            a[j] = std::isfinite(v) ? std::clamp(double(v), 0.0, 1.0) : 0.0;
            ++li;
        } else if (j < warm_start.size() && std::isfinite(warm_start[j])) {
            a[j] = std::clamp(double(warm_start[j]), 0.0, 1.0);
        }
    }
    for (int it = 0; it < std::max(1, iterations); ++it) {
        double change = 0;
        for (std::size_t j = 0; j < na; ++j) {
            if (S.look[j]) continue;
            const double hjj = S.h[j * na + j];
            if (hjj <= 1e-18) continue; // a channel whose recipe moves no masked vertex
            double r = g[j];
            for (std::size_t k = 0; k < na; ++k)
                if (k != j) r -= S.h[j * na + k] * a[k];
            const double nv = std::clamp(r / hjj, 0.0, 1.0);
            change = std::max(change, std::abs(nv - a[j]));
            a[j] = nv;
        }
        if (change < 1e-6) break;
    }
    // |O(Ra - f)|^2 = a'Ha - 2 a'g + f'Gf.
    double aha = 0, ag = 0, fgf = 0;
    for (std::size_t j = 0; j < na; ++j) {
        ag += a[j] * g[j];
        if (a[j] == 0.0) continue;
        for (std::size_t k = 0; k < na; ++k) aha += a[j] * S.h[j * na + k] * a[k];
    }
    for (std::size_t j = 0; j < ne; ++j) {
        if (f[j] == 0.0) continue;
        for (std::size_t k = 0; k < ne; ++k) fgf += f[j] * double(A.gram[j * ne + k]) * f[k];
    }
    const double sq = std::max(0.0, aha - 2.0 * ag + fgf);
    out.residual_m = A.mask_vertices ? std::sqrt(sq / double(A.mask_vertices)) : 0.0;
    for (std::size_t j = 0; j < na; ++j) out.weights[j] = float(a[j]);
    return out;
}

std::array<float, 8> eye_look_from_rotations(Vec3 left, Vec3 right) {
    constexpr double deg = 3.14159265358979323846 / 180.0;
    std::array<float, 8> out{};
    const Vec3 turns[2] = {left, right};
    for (int side = 0; side < 2; ++side) {
        const Vec3 r = turns[side];
        const float angle = math::length(r);
        // Gaze = the eye's forward (+Z) axis after the turn.
        const Vec3 fwd = angle > 1e-9f ? rotate_axis(Vec3{0, 0, 1}, r * (1.0f / angle), angle) : Vec3{0, 0, 1};
        const double up = std::asin(std::clamp(double(fwd.y), -1.0, 1.0));
        const double yaw = std::atan2(double(fwd.x), double(fwd.z)); // + toward the subject's left (+X)
        const double out_yaw = side == 0 ? yaw : -yaw;                // away from the nose
        float* o = out.data() + side * 4; // Down, In, Out, Up
        o[0] = float(std::clamp(-up / (25 * deg), 0.0, 1.0));
        o[1] = float(std::clamp(-out_yaw / (28 * deg), 0.0, 1.0));
        o[2] = float(std::clamp(out_yaw / (28 * deg), 0.0, 1.0));
        o[3] = float(std::clamp(up / (22 * deg), 0.0, 1.0));
    }
    return out;
}

} // namespace gamut::anatomy::gnm
