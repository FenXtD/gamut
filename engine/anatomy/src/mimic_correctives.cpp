// SPDX-License-Identifier: Apache-2.0
// MIMIC pose correctives (ADR-0621): MHR's pose-corrective network evaluated for poses of the
// 60-joint starter skeleton.
//
// Asset format (little-endian, written by tools/anatomy/bake_mimic_correctives.py):
//   "GMPC" u32 version=1, M=127 MHR joints, F=125 feature joints (2..M-1), H hidden units, P positions
//   M x { i32 parent, u8 driver, u8 parent driver, f32 P[3][3], f32 C[3][3] }  (row-major)
//   u32 K, u16[K] unit, u16[K] feature, f32[K] weight                   sparse first layer
//   H x { f32 scale, u32 n, u16[n] positions, i8[n][3] offsets }        blendshapes (metres x scale)
//   "GMPE"
// Driver/parent driver are starter joints whose world rotation deltas W drive the MHR joint and
// its parent; the joint's local MHR rotation is E = (W_par P)^T (W C). The feature is the first two
// columns of E minus identity; hidden = ReLU(first layer * feature); offsets = sum over units of
// (hidden - hidden at rest) * blendshape, so the rest pose is unchanged.
#include "gamut/anatomy/mimic.hpp"
#include "mimic_internal.hpp"

#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace gamut::anatomy::embedded {
std::span<const std::uint8_t> kMimicCorrectives();
} // namespace gamut::anatomy::embedded

namespace gamut::anatomy::mimic {
namespace {

using math::Quat;
using math::Vec3;
using M3 = std::array<float, 9>; // row-major
constexpr int kJoints = 60;      // starter layout

struct Joint {
    int parent{-1};
    std::uint8_t driver{0}, parent_driver{0};
    M3 p{}, c{};
};

struct Unit {
    float scale{0};
    std::vector<std::uint16_t> idx;
    std::vector<std::array<std::int8_t, 3>> d;
};

struct Net {
    std::uint32_t features{0}, hidden{0}, positions{0};
    std::vector<Joint> joints;
    std::vector<std::uint16_t> row, col;
    std::vector<float> w;
    std::vector<Unit> units;
    std::vector<float> rest; // hidden activations at the rest pose
};

class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> s) : s_(s) {}
    template <class T> void read(T* out, std::size_t n) {
        const std::size_t bytes = sizeof(T) * n;
        if (bytes == 0) return; // empty arrays: out may be null, and memcpy(null, ..., 0) is UB
        if (bytes > s_.size() - at_) throw std::runtime_error("mimic correctives: truncated");
        std::memcpy(out, s_.data() + at_, bytes);
        at_ += bytes;
    }
    template <class T> T get() {
        T v{};
        read(&v, 1);
        return v;
    }
    [[nodiscard]] std::size_t left() const { return s_.size() - at_; }

private:
    std::span<const std::uint8_t> s_;
    std::size_t at_{0};
};

M3 mat(Quat q) {
    const float x = q.x, y = q.y, z = q.z, w = q.w;
    return {1 - 2 * (y * y + z * z), 2 * (x * y - z * w),     2 * (x * z + y * w),
            2 * (x * y + z * w),     1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
            2 * (x * z - y * w),     2 * (y * z + x * w),     1 - 2 * (x * x + y * y)};
}

M3 mul(const M3& a, const M3& b) {
    M3 r{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            r[std::size_t(3 * i + j)] = a[std::size_t(3 * i)] * b[std::size_t(j)] + a[std::size_t(3 * i + 1)] * b[std::size_t(3 + j)] +
                                        a[std::size_t(3 * i + 2)] * b[std::size_t(6 + j)];
    return r;
}

// Hidden activations for starter world rotation deltas `W`.
void hidden(const Net& n, std::span<const M3> W, std::vector<float>& h) {
    std::vector<float> f(std::size_t(n.features) * 6);
    for (std::size_t m = 2; m < n.joints.size(); ++m) {
        const Joint& J = n.joints[m];
        const M3 a = mul(W[J.parent_driver], J.p), b = mul(W[J.driver], J.c);
        float* o = &f[(m - 2) * 6];
        for (int c = 0; c < 2; ++c)
            for (int r = 0; r < 3; ++r) // E[r][c] = sum_k a[k][r] b[k][c]
                o[3 * c + r] = a[std::size_t(r)] * b[std::size_t(c)] + a[std::size_t(3 + r)] * b[std::size_t(3 + c)] +
                               a[std::size_t(6 + r)] * b[std::size_t(6 + c)];
        o[0] -= 1.0f;
        o[4] -= 1.0f;
    }
    h.assign(n.hidden, 0.0f);
    for (std::size_t k = 0; k < n.w.size(); ++k) h[n.row[k]] += n.w[k] * f[n.col[k]];
    for (float& v : h) v = std::max(v, 0.0f);
}

Net load() {
    Reader r(embedded::kMimicCorrectives());
    char magic[4];
    r.read(magic, 4);
    if (std::memcmp(magic, "GMPC", 4) != 0) throw std::runtime_error("mimic correctives: bad magic");
    std::uint32_t h[5];
    r.read(h, 5);
    if (h[0] != 1 || h[1] < 3 || h[2] != h[1] - 2) throw std::runtime_error("mimic correctives: unsupported version");
    Net n;
    n.features = h[2];
    n.hidden = h[3];
    n.positions = h[4];
    if (n.positions != detail::mimic_topology().base_positions) throw std::runtime_error("mimic correctives: vertex count mismatch");
    n.joints.resize(h[1]);
    for (Joint& j : n.joints) {
        j.parent = r.get<std::int32_t>();
        j.driver = r.get<std::uint8_t>();
        j.parent_driver = r.get<std::uint8_t>();
        r.read(j.p.data(), 9);
        r.read(j.c.data(), 9);
        if (j.driver >= kJoints || j.parent_driver >= kJoints) throw std::runtime_error("mimic correctives: bad driver");
    }
    const auto k = r.get<std::uint32_t>();
    n.row.resize(k);
    n.col.resize(k);
    n.w.resize(k);
    r.read(n.row.data(), k);
    r.read(n.col.data(), k);
    r.read(n.w.data(), k);
    for (std::uint32_t i = 0; i < k; ++i)
        if (n.row[i] >= n.hidden || n.col[i] >= n.features * 6) throw std::runtime_error("mimic correctives: bad weight index");
    n.units.resize(n.hidden);
    for (Unit& u : n.units) {
        u.scale = r.get<float>();
        const auto c = r.get<std::uint32_t>();
        u.idx.resize(c);
        u.d.resize(c);
        r.read(u.idx.data(), c);
        r.read(u.d.data(), c);
        for (const std::uint16_t i : u.idx)
            if (i >= n.positions) throw std::runtime_error("mimic correctives: bad vertex index");
    }
    r.read(magic, 4);
    if (std::memcmp(magic, "GMPE", 4) != 0 || r.left() != 0) throw std::runtime_error("mimic correctives: bad trailer");
    std::vector<M3> I(kJoints, M3{1, 0, 0, 0, 1, 0, 0, 0, 1});
    hidden(n, I, n.rest);
    return n;
}

const Net& net() {
    static const Net n = load();
    return n;
}

// Per-position offsets in the asset frame (metres before the body's scale).
void position_offsets(const Body& body, const Pose& pose, std::vector<Vec3>& out) {
    const Net& n = net();
    const std::size_t nj = body.joints.size();
    std::vector<Quat> wr(nj);
    std::vector<M3> W(nj);
    for (std::size_t j = 0; j < nj; ++j) {
        const int p = body.joints[j].parent;
        wr[j] = p < 0 ? pose.rotation[j] : wr[std::size_t(p)] * pose.rotation[j];
        W[j] = mat(math::normalize(wr[j] * body.joints[j].world_rotation.conjugate()));
    }
    std::vector<float> h;
    hidden(n, W, h);
    const detail::MimicTopology topo = detail::mimic_topology(body.genitals.ok);
    out.assign(topo.positions, Vec3{});
    for (std::uint32_t s = 0; s < n.hidden; ++s) {
        const float dh = (h[s] - n.rest[s]) * n.units[s].scale;
        if (std::abs(dh) < 1e-9f) continue;
        const Unit& u = n.units[s];
        for (std::size_t i = 0; i < u.idx.size(); ++i) {
            Vec3& o = out[u.idx[i]];
            o.x += dh * float(u.d[i][0]);
            o.y += dh * float(u.d[i][1]);
            o.z += dh * float(u.d[i][2]);
        }
    }
    // Refined forefoot positions (ADR-0642) take their parents' mean.
    for (std::size_t k = 0; k < topo.parents.size(); ++k)
        out[topo.base_positions + k] = (out[topo.parents[k][0]] + out[topo.parents[k][1]]) * 0.5f;
}

} // namespace

bool pose_correctives(const Body& body, const Pose& pose, std::vector<Vec3>& offsets) {
    offsets.assign(body.positions.size(), Vec3{});
    const detail::MimicTopology topo = detail::mimic_topology(body.genitals.ok);
    if (body.model != Model::Mimic || body.subdivision != 0 || body.joints.size() != std::size_t(kJoints) ||
        pose.rotation.size() != body.joints.size() || body.positions.size() < topo.map.size())
        return false;
    std::vector<Vec3> po;
    position_offsets(body, pose, po);
    for (std::size_t v = 0; v < topo.map.size(); ++v) offsets[v] = po[topo.map[v]] * body.model_scale;
    // Added vertices (garments, ADR-1701) take the offset of their source skin vertex.
    for (std::size_t v = topo.map.size(); v < std::min(body.corrective_source.size(), offsets.size()); ++v)
        if (const std::uint32_t s = body.corrective_source[v]; s < topo.map.size()) offsets[v] = offsets[s];
    return true;
}

std::vector<std::uint8_t> pose_network_blob(const Body& body) {
    const detail::MimicTopology topo = detail::mimic_topology(body.genitals.ok);
    if (body.model != Model::Mimic || body.subdivision != 0 || body.joints.size() != std::size_t(kJoints) ||
        body.positions.size() < topo.map.size())
        return {};
    const Net& n = net();
    std::vector<std::uint8_t> out;
    const auto put = [&out](const void* p, std::size_t bytes) {
        const auto* b = static_cast<const std::uint8_t*>(p);
        out.insert(out.end(), b, b + bytes);
    };
    const auto u32 = [&](std::uint32_t v) { put(&v, 4); };
    put("GPCN", 4);
    u32(1);
    u32(n.features);
    u32(n.hidden);
    u32(std::uint32_t(n.w.size()));
    u32(n.positions);
    u32(std::uint32_t(topo.parents.size()));
    u32(std::uint32_t(body.positions.size()));
    put(&body.model_scale, 4);
    for (std::size_t m = 2; m < n.joints.size(); ++m) {
        const Joint& J = n.joints[m];
        const std::uint16_t d[2] = {J.driver, J.parent_driver};
        put(d, 4);
        put(J.p.data(), 36);
        put(J.c.data(), 36);
    }
    put(n.row.data(), n.row.size() * 2);
    put(n.col.data(), n.col.size() * 2);
    put(n.w.data(), n.w.size() * 4);
    put(n.rest.data(), n.rest.size() * 4);
    for (const Unit& u : n.units) {
        put(&u.scale, 4);
        u32(std::uint32_t(u.idx.size()));
        put(u.idx.data(), u.idx.size() * 2);
        put(u.d.data(), u.d.size() * 3);
    }
    for (const auto& pr : topo.parents) {
        u32(pr[0]);
        u32(pr[1]);
    }
    for (std::size_t v = 0; v < body.positions.size(); ++v) {
        std::uint32_t at = v < topo.map.size() ? topo.map[v] : ~0u;
        if (v >= topo.map.size() && v < body.corrective_source.size() && body.corrective_source[v] < topo.map.size())
            at = topo.map[body.corrective_source[v]]; // a garment vertex follows its skin (ADR-1701)
        u32(at);
    }
    put("GPCE", 4);
    return out;
}

void skin_corrected(const Body& body, const Pose& pose, std::vector<Vec3>& positions, std::vector<Vec3>& normals) {
    std::vector<Vec3> off;
    if (!pose_correctives(body, pose, off)) {
        skin(body, pose, positions, normals);
        return;
    }
    // Rest-frame normals change by the difference of area-weighted face normals of the corrected
    // and uncorrected surface, accumulated per welded position so UV seams stay smooth.
    const detail::MimicTopology topo = detail::mimic_topology(body.genitals.ok);
    std::vector<Vec3> n0(topo.positions), n1(topo.positions);
    for (std::size_t t = 0; t + 2 < topo.tri.size(); t += 3) {
        const std::uint32_t a = topo.tri[t], b = topo.tri[t + 1], c = topo.tri[t + 2];
        const Vec3 f0 = math::cross(body.positions[b] - body.positions[a], body.positions[c] - body.positions[a]);
        const Vec3 pa = body.positions[a] + off[a], pb = body.positions[b] + off[b], pc = body.positions[c] + off[c];
        const Vec3 f1 = math::cross(pb - pa, pc - pa);
        for (const std::uint32_t v : {a, b, c}) {
            n0[topo.map[v]] = n0[topo.map[v]] + f0;
            n1[topo.map[v]] = n1[topo.map[v]] + f1;
        }
    }
    const std::size_t nj = body.joints.size(), nv = body.positions.size();
    struct Xf {
        Quat q;
        Vec3 t;
    };
    std::vector<Quat> wr(nj);
    std::vector<Xf> xf(nj);
    for (std::size_t j = 0; j < nj; ++j) {
        const int p = body.joints[j].parent;
        wr[j] = p < 0 ? pose.rotation[j] : wr[std::size_t(p)] * pose.rotation[j];
        const Quat d = math::normalize(wr[j] * body.joints[j].world_rotation.conjugate());
        xf[j] = {d, pose.world_position[j] - d.rotate(body.joints[j].world_position)};
    }
    positions.resize(nv);
    normals.resize(nv);
    for (std::size_t v = 0; v < nv; ++v) {
        const Vec3 rp = body.positions[v] + off[v];
        Vec3 rn = body.normals[v];
        if (v < topo.map.size() && (off[v].x != 0.0f || off[v].y != 0.0f || off[v].z != 0.0f)) {
            const Vec3 a = n0[topo.map[v]], b = n1[topo.map[v]];
            const float la = math::length(a), lb = math::length(b);
            if (la > 1e-12f && lb > 1e-12f) {
                const Vec3 m = rn + b * (1.0f / lb) - a * (1.0f / la);
                const float lm = math::length(m);
                if (lm > 1e-6f) rn = m * (1.0f / lm);
            }
        }
        Vec3 pos{}, nrm{};
        for (int k = 0; k < kSkinInfluences; ++k) {
            const float w = body.skin_weights[v][std::size_t(k)];
            if (w <= 0.0f) continue;
            const Xf& x = xf[body.skin_joints[v][std::size_t(k)]];
            pos = pos + (x.q.rotate(rp) + x.t) * w;
            nrm = nrm + x.q.rotate(rn) * w;
        }
        positions[v] = pos;
        const float l = math::length(nrm);
        normals[v] = l > 1e-8f ? nrm * (1.0f / l) : rn;
    }
}

} // namespace gamut::anatomy::mimic
