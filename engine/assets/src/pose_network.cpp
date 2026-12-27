// SPDX-License-Identifier: Apache-2.0
// Run-time pose-corrective networks (ADR-1378). See gamut/assets/pose_network.hpp.
#include "gamut/assets/pose_network.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

namespace gamut::assets {
namespace {

class Reader {
public:
    explicit Reader(std::span<const std::uint8_t> s) : s_(s) {}
    template <class T> bool read(T* out, std::size_t n) {
        const std::size_t bytes = sizeof(T) * n;
        if (n > s_.size() || bytes > s_.size() - at_) return false;
        if (bytes) std::memcpy(out, s_.data() + at_, bytes);
        at_ += bytes;
        return true;
    }
    template <class T> bool get(T& v) { return read(&v, 1); }
    [[nodiscard]] std::size_t left() const { return s_.size() - at_; }

private:
    std::span<const std::uint8_t> s_;
    std::size_t at_{0};
};

using M3 = std::array<float, 9>; // row-major

// Rotation part of a skin matrix, Gram-Schmidt orthonormalised (removes scale).
M3 rotation_of(const math::Mat4& m) {
    math::Vec3 x{m.c[0].x, m.c[0].y, m.c[0].z}, y{m.c[1].x, m.c[1].y, m.c[1].z};
    const float lx = math::length(x);
    if (!(lx > 1e-12f)) return {1, 0, 0, 0, 1, 0, 0, 0, 1};
    x = x * (1.0f / lx);
    y = y - x * math::dot(x, y);
    const float ly = math::length(y);
    if (!(ly > 1e-12f)) return {1, 0, 0, 0, 1, 0, 0, 0, 1};
    y = y * (1.0f / ly);
    const math::Vec3 z = math::cross(x, y);
    return {x.x, y.x, z.x, x.y, y.y, z.y, x.z, y.z, z.z};
}

M3 mul(const M3& a, const float* b) {
    M3 r{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            r[std::size_t(3 * i + j)] = a[std::size_t(3 * i)] * b[j] + a[std::size_t(3 * i + 1)] * b[3 + j] + a[std::size_t(3 * i + 2)] * b[6 + j];
    return r;
}

} // namespace

std::string validate_pose_network(const ModelPoseNetwork& n, std::size_t skin_joints) {
    const std::size_t h = n.rest.size(), k = n.weight.size();
    if (n.joints.empty() || h == 0) return "empty pose network";
    if (n.row.size() != k || n.col.size() != k) return "pose network weight arrays differ in size";
    if (n.unit_scale.size() != h || n.unit_begin.size() != h + 1 || n.unit_begin.front() != 0 ||
        n.unit_begin.back() != n.unit_position.size() || n.unit_offset.size() != n.unit_position.size() * 3)
        return "pose network unit arrays are inconsistent";
    for (std::size_t u = 0; u < h; ++u)
        if (n.unit_begin[u] > n.unit_begin[u + 1] || !std::isfinite(n.unit_scale[u]) || !std::isfinite(n.rest[u]))
            return "pose network unit out of order";
    for (const auto& j : n.joints)
        if (j.driver >= skin_joints || j.parent >= skin_joints) return "pose network driver is not a skin joint";
    for (std::size_t i = 0; i < k; ++i)
        if (n.row[i] >= h || n.col[i] >= n.joints.size() * 6 || !std::isfinite(n.weight[i])) return "pose network weight index out of range";
    for (const std::uint16_t p : n.unit_position)
        if (p >= n.positions) return "pose network position out of range";
    for (std::size_t r = 0; r < n.refined.size(); ++r)
        if (n.refined[r][0] >= n.positions + r || n.refined[r][1] >= n.positions + r) return "pose network refined parent out of order";
    if (!std::isfinite(n.scale)) return "pose network scale";
    return {};
}

Result<ModelPoseNetwork> parse_pose_network(std::span<const std::uint8_t> blob, std::size_t skin_joints,
                                            std::vector<std::uint32_t>& vertex_positions) {
    const auto bad = [](const char* what) { return make_error(ErrorCode::ParseError, std::format("GAMUT_pose_correctives: {}", what)); };
    Reader r(blob);
    char magic[4];
    std::uint32_t h[7];
    if (!r.read(magic, 4) || std::memcmp(magic, "GPCN", 4) != 0) return bad("bad magic");
    if (!r.read(h, 7)) return bad("truncated header");
    if (h[0] != 1) return bad("unsupported version");
    const std::uint32_t F = h[1], H = h[2], K = h[3], P = h[4], R = h[5], V = h[6];
    // Sizes are bounded by what is left, so corrupt counts cannot allocate gigabytes.
    if (F == 0 || H == 0 || F > 65535 || H > 65536 || P > 65536 || std::uint64_t(K) * 8 > r.left() ||
        std::uint64_t(V) * 4 > r.left() || std::uint64_t(R) * 8 > r.left())
        return bad("bad counts");
    ModelPoseNetwork n;
    n.positions = P;
    if (!r.get(n.scale)) return bad("truncated");
    n.joints.resize(F);
    for (auto& j : n.joints)
        if (!r.get(j.driver) || !r.get(j.parent) || !r.read(j.p, 9) || !r.read(j.c, 9)) return bad("truncated joints");
    n.row.resize(K);
    n.col.resize(K);
    n.weight.resize(K);
    n.rest.resize(H);
    if (!r.read(n.row.data(), K) || !r.read(n.col.data(), K) || !r.read(n.weight.data(), K) || !r.read(n.rest.data(), H))
        return bad("truncated weights");
    n.unit_scale.resize(H);
    n.unit_begin.assign(1, 0);
    for (std::uint32_t u = 0; u < H; ++u) {
        std::uint32_t c = 0;
        if (!r.get(n.unit_scale[u]) || !r.get(c) || std::uint64_t(c) * 5 > r.left()) return bad("truncated units");
        const std::size_t at = n.unit_position.size();
        n.unit_position.resize(at + c);
        n.unit_offset.resize((at + c) * 3);
        if (!r.read(n.unit_position.data() + at, c) || !r.read(n.unit_offset.data() + at * 3, std::size_t(c) * 3)) return bad("truncated units");
        n.unit_begin.push_back(std::uint32_t(at + c));
    }
    n.refined.resize(R);
    vertex_positions.resize(V);
    if ((R && !r.read(n.refined.data()->data(), std::size_t(R) * 2)) || !r.read(vertex_positions.data(), V)) return bad("truncated maps");
    if (!r.read(magic, 4) || std::memcmp(magic, "GPCE", 4) != 0 || r.left() != 0) return bad("bad trailer");
    if (std::string e = validate_pose_network(n, skin_joints); !e.empty()) return bad(e.c_str());
    for (std::uint32_t& v : vertex_positions)
        if (v >= n.total_positions()) v = ~0u;
    return n;
}

std::uint64_t pose_network_offsets(const ModelPoseNetwork& n, std::span<const math::Mat4> skin, std::vector<math::Vec3>& out) {
    out.assign(n.total_positions(), math::Vec3{});
    std::vector<M3> W(skin.size());
    for (std::size_t j = 0; j < skin.size(); ++j) W[j] = rotation_of(skin[j]);
    const M3 I{1, 0, 0, 0, 1, 0, 0, 0, 1};
    std::vector<float> f(n.joints.size() * 6);
    for (std::size_t m = 0; m < n.joints.size(); ++m) {
        const auto& J = n.joints[m];
        const M3& wp = J.parent < W.size() ? W[J.parent] : I;
        const M3& wd = J.driver < W.size() ? W[J.driver] : I;
        const M3 a = mul(wp, J.p), b = mul(wd, J.c);
        float* o = &f[m * 6];
        for (int c = 0; c < 2; ++c)
            for (int rr = 0; rr < 3; ++rr) // E[r][c] = sum_k a[k][r] b[k][c]
                o[3 * c + rr] = a[std::size_t(rr)] * b[std::size_t(c)] + a[std::size_t(3 + rr)] * b[std::size_t(3 + c)] +
                                a[std::size_t(6 + rr)] * b[std::size_t(6 + c)];
        o[0] -= 1.0f;
        o[4] -= 1.0f;
    }
    std::vector<float> h(n.hidden(), 0.0f);
    for (std::size_t k = 0; k < n.weight.size(); ++k) h[n.row[k]] += n.weight[k] * f[n.col[k]];
    std::uint64_t sig = 1469598103934665603ull;
    bool any = false;
    for (std::size_t u = 0; u < h.size(); ++u) {
        const float dh = (std::max(h[u], 0.0f) - n.rest[u]) * n.unit_scale[u] * n.scale;
        // The activations' bits sign the pose (identical activations: identical offsets).
        std::uint32_t bits = 0;
        std::memcpy(&bits, &dh, 4);
        sig = (sig ^ bits) * 1099511628211ull;
        if (std::abs(dh) < 1e-12f) continue;
        any = any || std::abs(dh) * 127.0f > 1e-7f; // some offset reaches 0.1 micrometre
        for (std::uint32_t e = n.unit_begin[u]; e < n.unit_begin[u + 1]; ++e) {
            math::Vec3& o = out[n.unit_position[e]];
            const std::int8_t* d = &n.unit_offset[std::size_t(e) * 3];
            o.x += dh * float(d[0]);
            o.y += dh * float(d[1]);
            o.z += dh * float(d[2]);
        }
    }
    for (std::size_t k = 0; k < n.refined.size(); ++k)
        out[n.positions + k] = (out[n.refined[k][0]] + out[n.refined[k][1]]) * 0.5f;
    return any ? (sig == 0 ? 1 : sig) : 0;
}

void apply_pose_offsets(std::span<render::Vertex3D> vertices, std::span<const std::uint32_t> pose_positions,
                        std::span<const math::Vec3> offsets) {
    const std::size_t n = std::min(vertices.size(), pose_positions.size());
    for (std::size_t v = 0; v < n; ++v)
        if (const std::uint32_t p = pose_positions[v]; p < offsets.size()) vertices[v].position = vertices[v].position + offsets[p];
}

} // namespace gamut::assets
