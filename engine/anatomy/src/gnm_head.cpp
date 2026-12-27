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
    std::vector<std::array<float, 3>> id_scale;
    std::vector<std::int8_t> id_basis;   // nid * nsrc * 3
    std::vector<Shape> shapes;
};

const Asset& asset() {
    static const Asset A = [] {
        Asset a;
        Reader r{embedded::kGnmHead()};
        r.need(4);
        if (std::memcmp(r.data.data(), "GGNM", 4) != 0) throw std::runtime_error("gnm_head.bin: bad magic");
        r.at = 4;
        if (r.get<std::uint32_t>() != 1) throw std::runtime_error("gnm_head.bin: unsupported version");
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
        a.id_scale.resize(nid);
        a.id_basis.resize(std::size_t(nid) * nsrc * 3);
        std::vector<std::int8_t> tmp;
        for (std::uint32_t i = 0; i < nid; ++i) {
            a.identity_names.push_back(r.name());
            for (float& s : a.id_scale[i]) s = r.get<float>();
            r.array(tmp, std::size_t(nsrc) * 3);
            std::copy(tmp.begin(), tmp.end(), a.id_basis.begin() + std::ptrdiff_t(std::size_t(i) * nsrc * 3));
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
        const std::int8_t* q = A.id_basis.data() + c * n * 3;
        const double sx = double(k) * A.id_scale[c][0], sy = double(k) * A.id_scale[c][1], sz = double(k) * A.id_scale[c][2];
        for (std::size_t v = 0; v < n; ++v) {
            acc[v * 3 + 0] += sx * q[v * 3 + 0];
            acc[v * 3 + 1] += sy * q[v * 3 + 1];
            acc[v * 3 + 2] += sz * q[v * 3 + 2];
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
            if (k == 0.0f) continue;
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

} // namespace gamut::anatomy::gnm
