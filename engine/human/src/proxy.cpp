// SPDX-License-Identifier: Apache-2.0
// MakeHuman proxies (.mhclo): parsing, fitting to a shaped or posed base and weight transfer
// (ADR-0425). The format is MakeHuman's: header keys, then a `verts 0` block of either
// "i j k wi wj wk dx dy dz" (triangle binding) or a single base vertex index per line.
#include "gamut/human/human.hpp"
#include "gamut/core/charconv.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <map>

namespace gamut::human {

using math::Vec3;

namespace {

std::vector<std::string_view> tokens(std::string_view line) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) ++i;
        const std::size_t b = i;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r') ++i;
        if (i > b) out.push_back(line.substr(b, i - b));
    }
    return out;
}

bool to_u32(std::string_view s, std::uint32_t& v) {
    return gamut::from_chars_float(s.data(), s.data() + s.size(), v).ec == std::errc{} && !s.empty();
}

bool to_f(std::string_view s, float& v) {
    const auto r = gamut::from_chars_float(s.data(), s.data() + s.size(), v);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size() && std::isfinite(v);
}

} // namespace

Result<Proxy> parse_mhclo(std::string_view text) {
    Proxy p;
    bool in_verts = false;
    std::size_t line_no = 0;
    while (!text.empty()) {
        const std::size_t e = text.find('\n');
        const std::string_view line = text.substr(0, e);
        text = e == std::string_view::npos ? std::string_view{} : text.substr(e + 1);
        ++line_no;
        const auto t = tokens(line);
        if (t.empty() || t[0].starts_with('#')) continue;
        const auto bad = [&] { return make_error(ErrorCode::ParseError, "mhclo line " + std::to_string(line_no) + ": malformed"); };
        if (t[0] == "x_scale" || t[0] == "y_scale" || t[0] == "z_scale") {
            Proxy::Scale sc;
            if (t.size() < 4 || !to_u32(t[1], sc.a) || !to_u32(t[2], sc.b) || !to_f(t[3], sc.reference) || sc.reference <= 0)
                return bad();
            p.scale[static_cast<std::size_t>(t[0][0] - 'x')] = sc;
        } else if (t[0] == "name" && t.size() > 1) {
            p.name = std::string(t[1]);
        } else if (t[0] == "obj_file" && t.size() > 1) {
            p.obj_file = std::string(t[1]);
        } else if (t[0] == "verts") {
            in_verts = true;
        } else if (in_verts && t.size() == 9) {
            std::array<std::uint32_t, 3> r{};
            Vec3 w, o;
            if (!to_u32(t[0], r[0]) || !to_u32(t[1], r[1]) || !to_u32(t[2], r[2]) || !to_f(t[3], w.x) || !to_f(t[4], w.y) ||
                !to_f(t[5], w.z) || !to_f(t[6], o.x) || !to_f(t[7], o.y) || !to_f(t[8], o.z))
                return bad();
            p.refs.push_back(r);
            p.weights.push_back(w);
            p.offsets.push_back(o);
        } else if (in_verts && t.size() == 1) {
            std::uint32_t i = 0;
            if (!to_u32(t[0], i)) {
                in_verts = false;
                continue;
            }
            p.refs.push_back({i, i, i});
            p.weights.push_back({1, 0, 0});
            p.offsets.push_back({});
        } else if (in_verts) {
            in_verts = false; // the next section (delete_verts, ...) starts
        }
    }
    if (p.refs.empty()) return make_error(ErrorCode::ParseError, "mhclo: no vertex bindings");
    return p;
}

Result<std::vector<Vec3>> fit_proxy(const Proxy& proxy, std::span<const Vec3> base) {
    float sc[3] = {1, 1, 1};
    for (int ax = 0; ax < 3; ++ax) {
        const auto& s = proxy.scale[static_cast<std::size_t>(ax)];
        if (s.reference <= 0) continue;
        if (s.a >= base.size() || s.b >= base.size()) return make_error(ErrorCode::InvalidArgument, "mhclo: scale vertex past the base mesh");
        const float d = ax == 0 ? base[s.a].x - base[s.b].x : ax == 1 ? base[s.a].y - base[s.b].y : base[s.a].z - base[s.b].z;
        sc[ax] = std::abs(d) / s.reference;
    }
    std::vector<Vec3> out(proxy.refs.size());
    for (std::size_t i = 0; i < out.size(); ++i) {
        const auto& r = proxy.refs[i];
        if (r[0] >= base.size() || r[1] >= base.size() || r[2] >= base.size())
            return make_error(ErrorCode::InvalidArgument, "mhclo: binding past the base mesh");
        const Vec3 w = proxy.weights[i], o = proxy.offsets[i];
        out[i] = base[r[0]] * w.x + base[r[1]] * w.y + base[r[2]] * w.z + Vec3{o.x * sc[0], o.y * sc[1], o.z * sc[2]};
    }
    return out;
}

void proxy_skin(const Proxy& proxy, const RiggedHuman& human, std::vector<std::array<std::uint16_t, 4>>& joints,
                std::vector<std::array<float, 4>>& weights) {
    joints.assign(proxy.refs.size(), {0, 0, 0, 0});
    weights.assign(proxy.refs.size(), {1, 0, 0, 0});
    const std::size_t n = human.skin_joints.size();
    for (std::size_t i = 0; i < proxy.refs.size(); ++i) {
        std::map<std::uint16_t, float> acc;
        const float bw[3] = {proxy.weights[i].x, proxy.weights[i].y, proxy.weights[i].z};
        for (int k = 0; k < 3; ++k) {
            const std::uint32_t v = proxy.refs[i][static_cast<std::size_t>(k)];
            if (v >= n || !(bw[k] > 0)) continue;
            for (int q = 0; q < 4; ++q) acc[human.skin_joints[v][static_cast<std::size_t>(q)]] += bw[k] * human.skin_weights[v][static_cast<std::size_t>(q)];
        }
        std::vector<std::pair<float, std::uint16_t>> top;
        for (const auto& [j, w] : acc)
            if (w > 0) top.push_back({w, j});
        std::sort(top.begin(), top.end(), [](auto a, auto b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
        top.resize(std::min<std::size_t>(top.size(), 4));
        float sum = 0;
        for (const auto& t : top) sum += t.first;
        if (sum <= 0) continue;
        for (std::size_t q = 0; q < top.size(); ++q) {
            joints[i][q] = top[q].second;
            weights[i][q] = top[q].first / sum;
        }
        for (std::size_t q = top.size(); q < 4; ++q) {
            joints[i][q] = 0;
            weights[i][q] = 0;
        }
    }
}

} // namespace gamut::human
