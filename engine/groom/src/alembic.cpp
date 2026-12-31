// SPDX-License-Identifier: Apache-2.0
// Alembic (Ogawa) groom import, ADR-1935. The container layout follows the Alembic reference
// reader (lib/Alembic/Ogawa and lib/Alembic/AbcCoreOgawa): a 16-byte header ("Ogawa", a frozen
// byte, a version, the root group's offset), then groups (a child count and child offsets, the top
// bit marking data) and data blocks (a size and bytes). An archive's root group holds the file
// versions, the top object, the archive metadata, the time samplings and the indexed metadata;
// an object group holds its properties, its children and their headers; a compound property
// group holds its properties and their headers; an array property's sample n is data 2n (16-byte
// key, then values) and 2n + 1 (dimensions), a scalar's is data n.
#include "gamut/groom/alembic.hpp"

#include "gamut/groom/curves.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace gamut::groom {
namespace {

using math::Vec3;

constexpr std::uint64_t kDataBit = 0x8000000000000000ULL;
constexpr std::size_t kMaxDepth = 64;
constexpr std::size_t kMaxPoints = 64u << 20; // per ICurves object

Error bad(std::string_view what) { return make_error(ErrorCode::ParseError, std::format("alembic: {}", what)); }

// --- Ogawa container -------------------------------------------------------------------------

class Ogawa {
public:
    explicit Ogawa(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}

    [[nodiscard]] std::optional<std::uint64_t> u64(std::uint64_t pos) const {
        if (pos > bytes_.size() || bytes_.size() - pos < 8) return std::nullopt;
        std::uint64_t v = 0;
        std::memcpy(&v, bytes_.data() + pos, 8);
        return v;
    }
    // Children of the group at `pos` (0 = the empty group).
    [[nodiscard]] Result<std::vector<std::uint64_t>> group(std::uint64_t pos) const {
        std::vector<std::uint64_t> out;
        if (pos == 0) return out;
        if (pos & kDataBit) return bad("a group offset points at data");
        const auto n = u64(pos);
        if (!n) return bad("a group lies past the end of the file");
        if (*n > (bytes_.size() - pos - 8) / 8) return bad("a group has more children than the file holds");
        out.resize(static_cast<std::size_t>(*n));
        if (!out.empty()) std::memcpy(out.data(), bytes_.data() + pos + 8, out.size() * 8);
        return out;
    }
    // The bytes of data child `child` (top bit set; offset 0 = empty).
    [[nodiscard]] Result<std::span<const std::uint8_t>> data(std::uint64_t child) const {
        if (!(child & kDataBit)) return bad("a data offset points at a group");
        const std::uint64_t pos = child & ~kDataBit;
        if (pos == 0) return std::span<const std::uint8_t>{};
        const auto n = u64(pos);
        if (!n || *n > bytes_.size() - pos - 8) return bad("a data block lies past the end of the file");
        return bytes_.subspan(static_cast<std::size_t>(pos + 8), static_cast<std::size_t>(*n));
    }

private:
    std::span<const std::uint8_t> bytes_;
};

bool is_data(std::uint64_t child) { return (child & kDataBit) != 0; }

class Cursor {
public:
    explicit Cursor(std::span<const std::uint8_t> b) : b_(b) {}
    [[nodiscard]] bool done() const { return pos_ >= b_.size(); }
    [[nodiscard]] bool take(void* out, std::size_t n) {
        if (b_.size() - pos_ < n) return false;
        std::memcpy(out, b_.data() + pos_, n);
        pos_ += n;
        return true;
    }
    [[nodiscard]] bool hinted(std::uint32_t hint, std::uint32_t& out) {
        if (hint == 0) {
            std::uint8_t v = 0;
            if (!take(&v, 1)) return false;
            out = v;
        } else if (hint == 1) {
            std::uint16_t v = 0;
            if (!take(&v, 2)) return false;
            out = v;
        } else if (hint == 2) {
            return take(&out, 4);
        } else {
            return false;
        }
        return true;
    }
    [[nodiscard]] bool text(std::size_t n, std::string& out) {
        if (b_.size() - pos_ < n) return false;
        out.assign(reinterpret_cast<const char*>(b_.data() + pos_), n);
        pos_ += n;
        return true;
    }

private:
    std::span<const std::uint8_t> b_;
    std::size_t pos_{0};
};

// The value of `key` in Alembic metadata ("key=value;key=value").
std::string meta_value(std::string_view meta, std::string_view key) {
    std::size_t at = 0;
    while (at < meta.size()) {
        std::size_t end = meta.find(';', at);
        if (end == std::string_view::npos) end = meta.size();
        const std::string_view kv = meta.substr(at, end - at);
        const std::size_t eq = kv.find('=');
        if (eq != std::string_view::npos && kv.substr(0, eq) == key) return std::string(kv.substr(eq + 1));
        at = end + 1;
    }
    return {};
}

// --- Abc layer -------------------------------------------------------------------------------

enum class Pod : std::uint8_t { Bool, U8, I8, U16, I16, U32, I32, U64, I64, F16, F32, F64, String, Wstring };

std::size_t pod_bytes(Pod p) {
    switch (p) {
    case Pod::Bool: case Pod::U8: case Pod::I8: return 1;
    case Pod::U16: case Pod::I16: case Pod::F16: return 2;
    case Pod::U32: case Pod::I32: case Pod::F32: case Pod::Wstring: return 4;
    case Pod::U64: case Pod::I64: case Pod::F64: return 8;
    case Pod::String: return 1;
    }
    return 1;
}

float half_to_float(std::uint16_t h) {
    const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 0x1fu, man = h & 0x3ffu;
    float v = 0.0f;
    if (exp == 0) v = std::ldexp(static_cast<float>(man), -24);
    else if (exp == 31) v = man ? NAN : INFINITY;
    else v = std::ldexp(static_cast<float>(man | 0x400u), static_cast<int>(exp) - 25);
    return sign ? -v : v;
}

enum class PropKind : std::uint8_t { Compound, Scalar, Array };

struct PropHeader {
    std::string name;
    PropKind kind{PropKind::Compound};
    Pod pod{Pod::U8};
    std::uint32_t extent{1};
    std::uint32_t samples{0};
    // ADR-2312: samples first_changed..last_changed are stored; the ones before repeat sample 0
    // and the ones after repeat the last stored one.
    std::uint32_t first_changed{1}, last_changed{0};
    std::uint32_t time_sampling{0};
    std::string meta;
};

struct TimeSampling {
    double per_cycle{1.0};
    std::vector<double> times{0.0};
};

struct Archive {
    Ogawa ogawa;
    std::vector<std::string> indexed_meta;
    std::vector<TimeSampling> time_samplings; // ADR-2312
};

Result<std::vector<PropHeader>> read_prop_headers(const Archive& a, std::span<const std::uint8_t> buf) {
    std::vector<PropHeader> out;
    Cursor c(buf);
    while (!c.done()) {
        std::uint32_t info = 0;
        if (!c.take(&info, 4)) return bad("a property header is cut short");
        PropHeader h;
        const std::uint32_t type = info & 3u;
        h.kind = type == 0 ? PropKind::Compound : type == 1 ? PropKind::Scalar : PropKind::Array;
        const std::uint32_t hint = (info >> 2) & 3u;
        if (h.kind != PropKind::Compound) {
            const std::uint32_t pod = (info >> 4) & 0xfu;
            if (pod > static_cast<std::uint32_t>(Pod::Wstring)) return bad("a property has an unknown data type");
            h.pod = static_cast<Pod>(pod);
            h.extent = (info >> 12) & 0xffu;
            if (h.extent == 0) return bad("a property has extent 0");
            if (!c.hinted(hint, h.samples)) return bad("a property header is cut short");
            if (info & 0x0200u) {
                if (!c.hinted(hint, h.first_changed) || !c.hinted(hint, h.last_changed)) return bad("a property header is cut short");
            } else if (info & 0x0800u) {
                h.first_changed = h.last_changed = 0; // every sample repeats the first
            } else {
                h.first_changed = 1, h.last_changed = h.samples ? h.samples - 1 : 0;
            }
            if (info & 0x0100u)
                if (!c.hinted(hint, h.time_sampling)) return bad("a property header is cut short");
        }
        std::uint32_t name_size = 0;
        if (!c.hinted(hint, name_size) || name_size == 0 || !c.text(name_size, h.name)) return bad("a property name is cut short");
        const std::uint32_t meta_index = (info >> 20) & 0xffu;
        if (meta_index == 0xffu) {
            std::uint32_t n = 0;
            if (!c.hinted(hint, n) || !c.text(n, h.meta)) return bad("property metadata is cut short");
        } else if (meta_index < a.indexed_meta.size()) {
            h.meta = a.indexed_meta[meta_index];
        } else {
            return bad("a property names missing metadata");
        }
        out.push_back(std::move(h));
    }
    return out;
}

struct Compound {
    std::vector<std::uint64_t> children;
    std::vector<PropHeader> headers;
    [[nodiscard]] const PropHeader* find(std::string_view name, std::size_t& index) const {
        for (std::size_t i = 0; i < headers.size(); ++i)
            if (headers[i].name == name) {
                index = i;
                return &headers[i];
            }
        return nullptr;
    }
};

Result<Compound> read_compound(const Archive& a, std::uint64_t pos) {
    Compound c;
    auto kids = a.ogawa.group(pos);
    if (!kids) return kids.error();
    c.children = std::move(*kids);
    if (c.children.empty() || !is_data(c.children.back())) return c;
    auto buf = a.ogawa.data(c.children.back());
    if (!buf) return buf.error();
    auto headers = read_prop_headers(a, *buf);
    if (!headers) return headers.error();
    c.headers = std::move(*headers);
    if (c.headers.size() + 1 > c.children.size()) return bad("a compound property lists more properties than it holds");
    return c;
}

// The values of a property's first sample, as doubles (`extent` per element).
struct Values {
    std::vector<double> v;
    std::uint32_t extent{1};
    [[nodiscard]] std::size_t count() const { return extent ? v.size() / extent : 0; }
    [[nodiscard]] double at(std::size_t element, std::uint32_t component = 0) const { return v[element * extent + component]; }
};

Result<Values> decode(std::span<const std::uint8_t> raw, Pod pod, std::uint32_t extent) {
    if (pod == Pod::String || pod == Pod::Wstring) return bad("expected numbers, found text");
    if (raw.size() < 16) return Values{{}, extent}; // empty sample
    raw = raw.subspan(16);                          // the sample's key
    const std::size_t step = pod_bytes(pod);
    const std::size_t n = raw.size() / step;
    if (n > kMaxPoints * 4) return bad("a property is too large");
    Values out;
    out.extent = extent;
    out.v.resize(n);
    const std::uint8_t* p = raw.data();
    for (std::size_t i = 0; i < n; ++i, p += step) {
        switch (pod) {
        case Pod::Bool: case Pod::U8: out.v[i] = *p; break;
        case Pod::I8: out.v[i] = static_cast<std::int8_t>(*p); break;
        case Pod::U16: { std::uint16_t x; std::memcpy(&x, p, 2); out.v[i] = x; break; }
        case Pod::I16: { std::int16_t x; std::memcpy(&x, p, 2); out.v[i] = x; break; }
        case Pod::U32: { std::uint32_t x; std::memcpy(&x, p, 4); out.v[i] = x; break; }
        case Pod::I32: { std::int32_t x; std::memcpy(&x, p, 4); out.v[i] = x; break; }
        case Pod::U64: { std::uint64_t x; std::memcpy(&x, p, 8); out.v[i] = static_cast<double>(x); break; }
        case Pod::I64: { std::int64_t x; std::memcpy(&x, p, 8); out.v[i] = static_cast<double>(x); break; }
        case Pod::F16: { std::uint16_t x; std::memcpy(&x, p, 2); out.v[i] = half_to_float(x); break; }
        case Pod::F32: { float x; std::memcpy(&x, p, 4); out.v[i] = x; break; }
        case Pod::F64: { double x; std::memcpy(&x, p, 8); out.v[i] = x; break; }
        default: break;
        }
    }
    out.v.resize(out.count() * extent);
    return out;
}

// First sample of property `index` of `c` (scalar or array).
Result<Values> sample0(const Archive& a, const Compound& c, std::size_t index) {
    const PropHeader& h = c.headers[index];
    if (h.kind == PropKind::Compound) return bad(std::format("'{}' is a compound, expected values", h.name));
    if (h.samples == 0) return Values{{}, h.extent};
    auto kids = a.ogawa.group(c.children[index]);
    if (!kids) return kids.error();
    if (kids->empty() || !is_data((*kids)[0])) return bad(std::format("'{}' has no sample data", h.name));
    auto raw = a.ogawa.data((*kids)[0]);
    if (!raw) return raw.error();
    return decode(*raw, h.pod, h.extent);
}

// ADR-2312: sample `k` of property `index` (held samples resolved to the stored one).
Result<Values> sample_at(const Archive& a, const Compound& c, std::size_t index, std::uint32_t k) {
    const PropHeader& h = c.headers[index];
    if (h.kind == PropKind::Compound) return bad(std::format("'{}' is a compound, expected values", h.name));
    if (h.samples == 0) return Values{{}, h.extent};
    std::uint32_t stored = 0;
    if (k >= h.first_changed && !(h.first_changed == 0 && h.last_changed == 0))
        stored = (k >= h.last_changed ? h.last_changed : k) - h.first_changed + 1;
    auto kids = a.ogawa.group(c.children[index]);
    if (!kids) return kids.error();
    const std::size_t child = h.kind == PropKind::Array ? std::size_t{stored} * 2 : stored;
    if (child >= kids->size() || !is_data((*kids)[child])) return bad(std::format("'{}' has no sample {}", h.name, k));
    auto raw = a.ogawa.data((*kids)[child]);
    if (!raw) return raw.error();
    return decode(*raw, h.pod, h.extent);
}

// A value or geometry parameter: an array/scalar property, or a compound of ".vals" and
// ".indices" (an indexed GeomParam), expanded through its indices. nullopt when absent.
Result<std::optional<Values>> param(const Archive& a, const Compound& c, std::string_view name) {
    std::size_t i = 0;
    const PropHeader* h = c.find(name, i);
    if (!h) return std::optional<Values>{};
    if (h->kind != PropKind::Compound) {
        auto v = sample0(a, c, i);
        if (!v) return v.error();
        return std::optional<Values>{std::move(*v)};
    }
    auto sub = read_compound(a, c.children[i]);
    if (!sub) return sub.error();
    std::size_t vi = 0, ii = 0;
    if (!sub->find(".vals", vi)) return std::optional<Values>{};
    auto vals = sample0(a, *sub, vi);
    if (!vals) return vals.error();
    if (!sub->find(".indices", ii)) return std::optional<Values>{std::move(*vals)};
    auto idx = sample0(a, *sub, ii);
    if (!idx) return idx.error();
    Values out;
    out.extent = vals->extent;
    out.v.reserve(idx->v.size() * out.extent);
    for (const double d : idx->v) {
        const auto k = static_cast<std::size_t>(d);
        if (d < 0 || k >= vals->count()) return bad(std::format("'{}' indexes past its values", name));
        for (std::uint32_t e = 0; e < out.extent; ++e) out.v.push_back(vals->at(k, e));
    }
    return std::optional<Values>{std::move(out)};
}

// --- Transforms (Imath convention: row vectors, p' = p * M) ----------------------------------

using M44 = std::array<std::array<double, 4>, 4>;
M44 identity() {
    M44 m{};
    for (int i = 0; i < 4; ++i) m[static_cast<std::size_t>(i)][static_cast<std::size_t>(i)] = 1.0;
    return m;
}
M44 mul(const M44& a, const M44& b) {
    M44 r{};
    for (std::size_t i = 0; i < 4; ++i)
        for (std::size_t j = 0; j < 4; ++j)
            for (std::size_t k = 0; k < 4; ++k) r[i][j] += a[i][k] * b[k][j];
    return r;
}
M44 axis_angle(double x, double y, double z, double degrees) {
    const double len = std::sqrt(x * x + y * y + z * z);
    M44 m = identity();
    if (!(len > 0)) return m;
    x /= len, y /= len, z /= len;
    const double t = degrees * 3.14159265358979323846 / 180.0, c = std::cos(t), s = std::sin(t), k = 1 - c;
    // Column-vector rotation R, stored transposed for row vectors.
    const double r[3][3] = {{c + x * x * k, x * y * k - z * s, x * z * k + y * s},
                            {y * x * k + z * s, c + y * y * k, y * z * k - x * s},
                            {z * x * k - y * s, z * y * k + x * s, c + z * z * k}};
    for (std::size_t i = 0; i < 3; ++i)
        for (std::size_t j = 0; j < 3; ++j) m[j][i] = r[i][j];
    return m;
}
Vec3 apply(const M44& m, Vec3 p) {
    const double x = p.x, y = p.y, z = p.z;
    return {static_cast<float>(x * m[0][0] + y * m[1][0] + z * m[2][0] + m[3][0]),
            static_cast<float>(x * m[0][1] + y * m[1][1] + z * m[2][1] + m[3][1]),
            static_cast<float>(x * m[0][2] + y * m[1][2] + z * m[2][2] + m[3][2])};
}

// The local matrix of an Xform's ".xform" compound, and whether it inherits its parent's.
Result<std::pair<M44, bool>> read_xform(const Archive& a, const Compound& x) {
    bool inherits = true;
    std::size_t i = 0;
    if (x.find(".inherits", i)) {
        auto v = sample0(a, x, i);
        if (!v) return v.error();
        if (!v->v.empty()) inherits = v->v[0] != 0;
    }
    std::vector<std::uint8_t> ops;
    if (x.find(".ops", i)) {
        auto v = sample0(a, x, i);
        if (!v) return v.error();
        for (const double d : v->v) ops.push_back(static_cast<std::uint8_t>(d));
    }
    Values vals;
    if (x.find(".vals", i)) {
        auto v = sample0(a, x, i);
        if (!v) return v.error();
        vals = std::move(*v);
    }
    M44 ret = identity();
    std::size_t ch = 0;
    const auto get = [&](std::size_t k) { return ch + k < vals.v.size() ? vals.v[ch + k] : 0.0; };
    for (const std::uint8_t code : ops) {
        const std::uint8_t type = code >> 4;
        M44 m = identity();
        std::size_t used = 0;
        switch (type) {
        case 0: m[0][0] = get(0), m[1][1] = get(1), m[2][2] = get(2), used = 3; break; // scale
        case 1: m[3][0] = get(0), m[3][1] = get(1), m[3][2] = get(2), used = 3; break; // translate
        case 2: m = axis_angle(get(0), get(1), get(2), get(3)), used = 4; break;       // rotate
        case 3:                                                                       // matrix
            for (std::size_t r = 0; r < 4; ++r)
                for (std::size_t cc = 0; cc < 4; ++cc) m[r][cc] = get(4 * r + cc);
            used = 16;
            break;
        case 4: m = axis_angle(1, 0, 0, get(0)), used = 1; break;
        case 5: m = axis_angle(0, 1, 0, get(0)), used = 1; break;
        case 6: m = axis_angle(0, 0, 1, get(0)), used = 1; break;
        default: return bad(std::format("unknown transform operation {}", static_cast<int>(type)));
        }
        ch += used;
        ret = mul(m, ret);
    }
    for (const auto& row : ret)
        for (const double d : row)
            if (!std::isfinite(d)) return bad("a transform is not finite");
    return std::pair{ret, inherits};
}

// --- Curves ----------------------------------------------------------------------------------

Vec3 cubic(const std::array<Vec3, 4>& p, const std::array<float, 4>& w) {
    return p[0] * w[0] + p[1] * w[1] + p[2] * w[2] + p[3] * w[3];
}

// A polyline through curve `cv` of basis `basis` (Alembic BasisType) and type (0 cubic, 1 linear).
std::vector<Vec3> evaluate(std::span<const Vec3> cv, std::uint8_t type, std::uint8_t basis) {
    std::vector<Vec3> out;
    if (type != 0 || cv.size() < 4 || basis == 0 || basis > 3) return {cv.begin(), cv.end()};
    constexpr int kSteps = 4;
    const auto push = [&](const std::array<Vec3, 4>& p, int b) {
        for (int s = (out.empty() ? 0 : 1); s <= kSteps; ++s) {
            const float t = static_cast<float>(s) / kSteps, t2 = t * t, t3 = t2 * t, u = 1 - t;
            std::array<float, 4> w{};
            if (b == 1) w = {u * u * u, 3 * u * u * t, 3 * u * t * t, t3};                                   // Bezier
            else if (b == 2) w = {u * u * u / 6, (3 * t3 - 6 * t2 + 4) / 6, (-3 * t3 + 3 * t2 + 3 * t + 1) / 6, t3 / 6}; // B-spline
            else w = {(-t3 + 2 * t2 - t) / 2, (3 * t3 - 5 * t2 + 2) / 2, (-3 * t3 + 4 * t2 + t) / 2, (t3 - t2) / 2}; // Catmull-Rom
            out.push_back(cubic(p, w));
        }
    };
    if (basis == 1) { // Bezier: segments of 4 sharing ends
        for (std::size_t i = 0; i + 3 < cv.size(); i += 3) push({cv[i], cv[i + 1], cv[i + 2], cv[i + 3]}, 1);
        return out;
    }
    // B-spline is clamped (end points tripled) so roots stay on the scalp; Catmull-Rom gets
    // phantom ends so it passes through every point.
    std::vector<Vec3> p;
    if (basis == 2) {
        p.push_back(cv.front()), p.push_back(cv.front());
        p.insert(p.end(), cv.begin(), cv.end());
        p.push_back(cv.back()), p.push_back(cv.back());
    } else {
        p.push_back(cv[0] * 2.0f - cv[1]);
        p.insert(p.end(), cv.begin(), cv.end());
        p.push_back(cv[cv.size() - 1] * 2.0f - cv[cv.size() - 2]);
    }
    for (std::size_t i = 0; i + 3 < p.size(); ++i) push({p[i], p[i + 1], p[i + 2], p[i + 3]}, basis);
    return out;
}

float arc_length(std::span<const Vec3> c) {
    float s = 0.0f;
    for (std::size_t i = 1; i < c.size(); ++i) s += length(c[i] - c[i - 1]);
    return s;
}

// ADR-2312: where a curves object's P lives, to read its later samples.
struct PointSource {
    Compound geom;
    std::size_t p{0};
    M44 world;
    std::uint8_t type{1}, basis{0};
    std::size_t cvs{0};
};

struct Curve {
    std::uint32_t source{0};        // ADR-2312: PointSource index
    std::size_t first_cv{0};        // its control points in that P
    std::vector<Vec3> points; // metres
    std::uint32_t cvs{0};     // control points in the file
    float root_width{-1}, tip_width{-1};
    Vec3 root_color{-1, -1, -1}, tip_color{-1, -1, -1};
    bool guide{false};
};

struct LayerBuild {
    std::string name;
    std::vector<Curve> curves;
    std::vector<std::size_t> guide_curves; // ADR-2312: the curves that became guides, in guide order
};

// A per-curve value from a constant (1), uniform (one per curve) or vertex (one per CV) param.
struct Scoped {
    const Values* v{nullptr};
    std::size_t curves{0}, cvs{0};
    [[nodiscard]] bool has() const { return v && v->count() > 0; }
    [[nodiscard]] double at(std::size_t curve, std::size_t cv, std::uint32_t comp = 0) const {
        const std::size_t n = v->count();
        if (n == cvs && cvs != curves) return v->at(cv, comp);
        if (n == curves) return v->at(curve, comp);
        return v->at(0, comp); // constant (or a count we cannot place: take the first)
    }
};

struct Walker {
    const Archive& a;
    const AlembicImport& opt;
    AlembicReport& report;
    std::map<std::pair<std::uint32_t, std::int64_t>, LayerBuild> layers;
    std::vector<PointSource> sources; // ADR-2312
    std::uint32_t object_index{0};

    Result<void> curves(const Compound& geom, const std::string& name, const M44& world) {
        std::size_t i = 0;
        if (!geom.find("P", i)) return bad(std::format("curves '{}' have no P", name));
        auto p = sample0(a, geom, i);
        if (!p) return p.error();
        if (p->extent != 3) return bad(std::format("curves '{}': P is not 3D", name));
        if (!geom.find("nVertices", i)) return bad(std::format("curves '{}' have no nVertices", name));
        auto nv = sample0(a, geom, i);
        if (!nv) return nv.error();
        std::uint8_t type = 1, basis = 0;
        if (geom.find("curveBasisAndType", i)) {
            auto bt = sample0(a, geom, i);
            if (!bt) return bt.error();
            if (bt->v.size() >= 3) type = static_cast<std::uint8_t>(bt->v[0]), basis = static_cast<std::uint8_t>(bt->v[2]);
        }
        const std::size_t cvs = p->count(), ncurves = nv->v.size();
        if (cvs > kMaxPoints) return bad(std::format("curves '{}' have too many points", name));
        std::size_t total = 0;
        for (const double n : nv->v) {
            if (n < 0 || n > static_cast<double>(cvs)) return bad(std::format("curves '{}': bad vertex count", name));
            total += static_cast<std::size_t>(n);
        }
        if (total != cvs) return bad(std::format("curves '{}': vertex counts sum to {} but P has {}", name, total, cvs));

        Compound arb;
        if (geom.find(".arbGeomParams", i) && geom.headers[i].kind == PropKind::Compound) {
            auto c = read_compound(a, geom.children[i]);
            if (!c) return c.error();
            arb = std::move(*c);
        }
        const auto get = [&](const Compound& c, std::string_view n) -> Result<std::optional<Values>> {
            return c.headers.empty() ? Result<std::optional<Values>>{std::optional<Values>{}} : param(a, c, n);
        };
        auto gw = get(arb, "groom_width");
        if (!gw) return gw.error();
        auto w = *gw ? std::move(gw) : get(geom, "width");
        if (!w) return w.error();
        auto color = get(arb, "groom_color");
        if (!color) return color.error();
        auto guide = get(arb, "groom_guide");
        if (!guide) return guide.error();
        auto group = get(arb, "groom_group_id");
        if (!group) return group.error();
        const auto scoped = [&](const std::optional<Values>& v) { return Scoped{v ? &*v : nullptr, ncurves, cvs}; };
        const Scoped sw = scoped(*w), sc = scoped(*color), sg = scoped(*guide), sgr = scoped(*group);
        const bool rgb = sc.has() && (*color)->extent >= 3;

        ++report.curve_objects;
        const std::uint32_t obj = object_index++;
        std::size_t p_index = 0;
        (void)geom.find("P", p_index);
        const auto source = static_cast<std::uint32_t>(sources.size());
        sources.push_back({geom, p_index, world, type, basis, cvs});
        std::size_t first = 0;
        std::vector<Vec3> cv;
        for (std::size_t c = 0; c < ncurves; ++c) {
            const auto n = static_cast<std::size_t>(nv->v[c]);
            const std::size_t last = first + (n ? n - 1 : 0);
            cv.clear();
            for (std::size_t k = first; k < first + n; ++k) {
                const Vec3 local{static_cast<float>(p->at(k, 0)), static_cast<float>(p->at(k, 1)), static_cast<float>(p->at(k, 2))};
                cv.push_back(apply(world, local) * opt.scale);
            }
            ++report.curves;
            Curve out;
            out.source = source;
            out.first_cv = first;
            out.points = evaluate(cv, type, basis);
            out.cvs = static_cast<std::uint32_t>(n);
            bool finite_pts = true;
            for (const Vec3 q : out.points) finite_pts = finite_pts && std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z);
            if (n < 2 || !finite_pts || arc_length(out.points) < 1e-4f) {
                ++report.skipped;
                first += n;
                continue;
            }
            if (sw.has()) {
                out.root_width = static_cast<float>(std::abs(sw.at(c, first))) * opt.scale;
                out.tip_width = static_cast<float>(std::abs(sw.at(c, last))) * opt.scale;
            }
            if (rgb) {
                out.root_color = {static_cast<float>(sc.at(c, first, 0)), static_cast<float>(sc.at(c, first, 1)), static_cast<float>(sc.at(c, first, 2))};
                out.tip_color = {static_cast<float>(sc.at(c, last, 0)), static_cast<float>(sc.at(c, last, 1)), static_cast<float>(sc.at(c, last, 2))};
            }
            out.guide = sg.has() && sg.at(c, first) != 0;
            report.file_guides += out.guide ? 1u : 0u;
            const std::int64_t gid = sgr.has() ? static_cast<std::int64_t>(sgr.at(c, first)) : 0;
            LayerBuild& lb = layers[{obj, gid}];
            if (lb.name.empty()) lb.name = sgr.has() ? std::format("{}_{}", name, gid) : name;
            lb.curves.push_back(std::move(out));
            first += n;
        }
        return {};
    }

    Result<void> object(std::uint64_t pos, const std::string& name, const std::string& meta, const M44& parent, std::size_t depth) {
        if (depth > kMaxDepth) return bad("objects are nested too deeply");
        auto kids = a.ogawa.group(pos);
        if (!kids) return kids.error();
        M44 world = parent;
        const std::string schema = meta_value(meta, "schema");
        if (!kids->empty() && !is_data((*kids)[0]) && (schema.starts_with("AbcGeom_Xform") || schema.starts_with("AbcGeom_Curve"))) {
            auto props = read_compound(a, (*kids)[0]);
            if (!props) return props.error();
            std::size_t i = 0;
            if (schema.starts_with("AbcGeom_Xform") && props->find(".xform", i) && props->headers[i].kind == PropKind::Compound) {
                auto x = read_compound(a, props->children[i]);
                if (!x) return x.error();
                auto m = read_xform(a, *x);
                if (!m) return m.error();
                world = m->second ? mul(m->first, parent) : m->first;
                ++report.transforms;
            } else if (schema.starts_with("AbcGeom_Curve") && props->find(".geom", i) && props->headers[i].kind == PropKind::Compound) {
                auto g = read_compound(a, props->children[i]);
                if (!g) return g.error();
                if (auto r = curves(*g, name, world); !r) return r.error();
            }
        }
        // Children: headers in the last data block, child i in group i + 1.
        if (kids->empty() || !is_data(kids->back())) return {};
        auto buf = a.ogawa.data(kids->back());
        if (!buf) return buf.error();
        if (buf->size() <= 32) return {};
        Cursor c(buf->first(buf->size() - 32)); // the last 32 bytes are hashes
        std::size_t index = 0;
        while (!c.done()) {
            std::uint32_t name_size = 0;
            std::string child_name, child_meta;
            std::uint8_t meta_index = 0;
            if (!c.take(&name_size, 4) || name_size == 0 || !c.text(name_size, child_name) || !c.take(&meta_index, 1))
                return bad("an object header is cut short");
            if (meta_index == 0xff) {
                std::uint32_t n = 0;
                if (!c.take(&n, 4) || !c.text(n, child_meta)) return bad("object metadata is cut short");
            } else if (meta_index < a.indexed_meta.size()) {
                child_meta = a.indexed_meta[meta_index];
            } else {
                return bad("an object names missing metadata");
            }
            ++index;
            if (index + 1 > kids->size()) return bad("an object lists more children than it holds");
            const std::uint64_t child = (*kids)[index];
            if (is_data(child)) return bad("an object's child is not a group");
            if (auto r = object(child, child_name, child_meta, world, depth + 1); !r) return r.error();
        }
        return {};
    }
};

std::uint32_t spread(std::uint32_t v) { // 10 bits to every third of 30
    v &= 0x3ffu;
    v = (v | (v << 16)) & 0x030000ffu;
    v = (v | (v << 8)) & 0x0300f00fu;
    v = (v | (v << 4)) & 0x030c30c3u;
    v = (v | (v << 2)) & 0x09249249u;
    return v;
}

float median(std::vector<float> v) {
    if (v.empty()) return -1.0f;
    const auto mid = v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2);
    std::nth_element(v.begin(), mid, v.end());
    return *mid;
}

Result<Layer> build_layer(LayerBuild& lb, const AlembicImport& opt) {
    std::vector<const Curve*> guides;
    std::size_t strands = 0;
    for (const Curve& c : lb.curves)
        if (c.guide) guides.push_back(&c);
    if (!guides.empty()) {
        strands = lb.curves.size() - guides.size();
        if (strands == 0) strands = guides.size();
    } else {
        // Spread the guides evenly over the roots: every k-th strand in Morton order.
        strands = lb.curves.size();
        Vec3 lo = lb.curves[0].points[0], hi = lo;
        for (const Curve& c : lb.curves) lo = min(lo, c.points[0]), hi = max(hi, c.points[0]);
        const Vec3 ext = max(hi - lo, Vec3{1e-6f, 1e-6f, 1e-6f});
        std::vector<std::pair<std::uint32_t, std::uint32_t>> order(lb.curves.size());
        for (std::size_t i = 0; i < lb.curves.size(); ++i) {
            const Vec3 r = lb.curves[i].points[0] - lo;
            const Vec3 q{r.x / ext.x * 1023.0f, r.y / ext.y * 1023.0f, r.z / ext.z * 1023.0f};
            const auto qi = [](float f) { return static_cast<std::uint32_t>(std::clamp(f, 0.0f, 1023.0f)); };
            order[i] = {spread(qi(q.x)) | (spread(qi(q.y)) << 1) | (spread(qi(q.z)) << 2), static_cast<std::uint32_t>(i)};
        }
        std::sort(order.begin(), order.end());
        const std::size_t per = std::max<std::size_t>(1, opt.strands_per_guide);
        const std::size_t want = std::clamp<std::size_t>((strands + per - 1) / per, 1, std::max<std::uint32_t>(1, opt.max_guides));
        for (std::size_t k = 0; k < want; ++k) guides.push_back(&lb.curves[order[(2 * k + 1) * order.size() / (2 * want)].second]);
    }
    lb.guide_curves.clear();
    for (const Curve* c : guides) lb.guide_curves.push_back(static_cast<std::size_t>(c - lb.curves.data()));

    Style s = region_style(Region::Custom);
    std::vector<float> counts;
    for (const Curve* c : guides) counts.push_back(static_cast<float>(c->cvs)); // the file's resolution, not the evaluated one
    s.segments = opt.segments ? std::clamp<std::uint32_t>(opt.segments, 1, kMaxGuideSegments)
                              : std::clamp<std::uint32_t>(static_cast<std::uint32_t>(median(counts)) - 1, 4, 64);
    std::vector<float> lengths, rw, tw;
    Vec3 rc{}, tc{};
    std::size_t colored = 0;
    for (const Curve& c : lb.curves) {
        lengths.push_back(arc_length(c.points));
        if (c.root_width >= 0) rw.push_back(c.root_width), tw.push_back(c.tip_width);
        if (c.root_color.x >= 0) rc = rc + c.root_color, tc = tc + c.tip_color, ++colored;
    }
    s.length = median(lengths);
    if (!rw.empty()) {
        s.root_width = std::max(median(rw), 1e-6f);
        s.tip_width = std::max(median(tw), 1e-7f);
    }
    if (colored) s.root_color = rc / static_cast<float>(colored), s.tip_color = tc / static_cast<float>(colored);
    s.curl_radius = 0.0f, s.curl_frequency = 0.0f, s.frizz = 0.0f, s.length_variation = 0.0f;

    Layer l;
    l.name = lb.name;
    l.region = Region::Custom;
    l.seed = 1;
    for (const Curve* c : guides) {
        Guide g;
        g.points = resample_curve(c->points, s.segments + 1);
        g.root = g.points[0];
        const Vec3 d = g.points[1] - g.points[0];
        const float len = length(d);
        g.normal = len > 0 ? d / len : Vec3{0, 1, 0};
        l.guides.push_back(std::move(g));
    }
    // Guide spacing: mean distance from a guide's root to its nearest neighbour (up to 2000
    // queries), so binding cooks strands within reach of each guide (ADR-1929).
    if (l.guides.size() > 1) {
        const std::size_t step = std::max<std::size_t>(1, l.guides.size() / 2000);
        double sum = 0.0;
        std::size_t n = 0;
        for (std::size_t i = 0; i < l.guides.size(); i += step) {
            float best = INFINITY;
            for (std::size_t j = 0; j < l.guides.size(); ++j)
                if (j != i) {
                    const Vec3 d2 = l.guides[j].root - l.guides[i].root;
                    best = std::min(best, dot(d2, d2));
                }
            if (std::isfinite(best) && best > 0) sum += std::sqrt(best), ++n;
        }
        if (n) s.guide_spacing = static_cast<float>(sum / static_cast<double>(n));
        const double area_cm2 = static_cast<double>(l.guides.size()) * s.guide_spacing * s.guide_spacing * 1e4;
        if (area_cm2 > 0) s.density = static_cast<float>(static_cast<double>(strands) / area_cm2);
    }
    l.authored_strands = static_cast<std::uint32_t>(std::min<std::size_t>(strands, 4000000));
    s.max_strands = std::max(s.max_strands, l.authored_strands);
    l.style = s;
    if (opt.keep_strands) {
        // ADR-2304: the file's render strands, kept as drawn and bound to the guides. Without guide
        // curves every curve is a strand (the picked guides are strands too).
        const bool marked = std::any_of(lb.curves.begin(), lb.curves.end(), [](const Curve& c) { return c.guide; });
        std::vector<const Curve*> render;
        for (const Curve& c : lb.curves)
            if (!marked || !c.guide) render.push_back(&c);
        if (render.empty())
            for (const Curve& c : lb.curves) render.push_back(&c);
        std::vector<float> cvs;
        for (const Curve* c : render) cvs.push_back(static_cast<float>(c->cvs));
        auto segs = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(std::max(median(cvs), 2.0f)) - 1, 4, 128);
        if (opt.strand_segments) segs = std::clamp<std::uint32_t>(opt.strand_segments, 1, kMaxRenderSegments);
        // Fit the layer's point budget by coarsening rather than dropping strands.
        const std::size_t budget = kMaxAuthoredPoints / std::max<std::size_t>(render.size(), 1);
        if (budget < std::size_t{segs} + 1) segs = static_cast<std::uint32_t>(std::max<std::size_t>(budget, 1) - 1);
        if (segs >= 1) {
            std::vector<Vec3> pts;
            std::vector<std::uint32_t> first{0};
            std::vector<float> widths;
            std::vector<Vec3> colors;
            const bool has_w = std::any_of(render.begin(), render.end(), [](const Curve* c) { return c->root_width >= 0; });
            const bool has_c = std::any_of(render.begin(), render.end(), [](const Curve* c) { return c->root_color.x >= 0; });
            const auto ratio = [](float v, float base) { return base > 0 ? v / base : 1.0f; };
            for (const Curve* c : render) {
                pts.insert(pts.end(), c->points.begin(), c->points.end());
                first.push_back(static_cast<std::uint32_t>(pts.size()));
                if (has_w) widths.push_back(c->root_width > 0 ? std::max(ratio(c->root_width, s.root_width), 1e-3f) : 1.0f);
                if (has_c)
                    colors.push_back(c->root_color.x >= 0 ? Vec3{ratio(c->root_color.x, s.root_color.x), ratio(c->root_color.y, s.root_color.y),
                                                                 ratio(c->root_color.z, s.root_color.z)}
                                                          : Vec3{1, 1, 1});
            }
            l.style.render_segments = segs == l.style.segments ? 0 : segs;
            if (auto r = bind_authored_strands(l, {pts, first, widths, colors}); !r) return r.error();
            l.style.max_strands = std::max(l.style.max_strands, static_cast<std::uint32_t>(l.strands.size()));
        }
    }
    return l;
}

// ADR-2312: P's later samples, as each guide's offsets from its rest (first-sample) shape.
Result<void> bake_guide_caches(const Archive& a, const std::vector<PointSource>& sources, const std::vector<LayerBuild*>& built, Groom& g,
                               const AlembicImport& opt, AlembicReport& rep) {
    std::uint32_t frames = 0;
    const PropHeader* timed = nullptr;
    for (const PointSource& s : sources) {
        const PropHeader& h = s.geom.headers[s.p];
        if (h.samples > frames) frames = h.samples, timed = &h;
    }
    frames = std::min(frames, std::max<std::uint32_t>(opt.max_frames, 1));
    if (frames < 2 || !timed) return {};
    // The rate: uniform sampling holds one time per cycle; cyclic ones several; acyclic ones
    // list every time (mean step).
    double fps = 24.0;
    if (timed->time_sampling < a.time_samplings.size()) {
        const TimeSampling& t = a.time_samplings[timed->time_sampling];
        const std::size_t n = t.times.size();
        if (n == 1 && t.per_cycle > 0 && t.per_cycle < 1e6) fps = 1.0 / t.per_cycle;
        else if (n > 1 && t.per_cycle > 0 && t.per_cycle < 1e6) fps = static_cast<double>(n) / t.per_cycle;
        else if (n > 1 && t.times.back() > t.times.front()) fps = static_cast<double>(n - 1) / (t.times.back() - t.times.front());
    }
    if (!(fps > 0) || !std::isfinite(fps) || fps > 1000.0) fps = 24.0;
    for (std::size_t li = 0; li < g.layers.size(); ++li) {
        const std::size_t per = g.layers[li].guides.size() * (g.layers[li].style.segments + 1);
        if (per) frames = std::min<std::uint32_t>(frames, static_cast<std::uint32_t>(std::max<std::size_t>(kMaxCacheOffsets / per, 1)));
    }
    if (frames < 2) return {};
    for (Layer& l : g.layers) {
        l.cache = {};
        l.cache.fps = static_cast<float>(fps);
        l.cache.frames = frames;
        l.cache.offsets.assign(std::size_t{frames} * l.guides.size() * (l.style.segments + 1), Vec3{});
    }
    std::vector<std::optional<Values>> frame_p(sources.size());
    std::vector<Vec3> cv;
    bool moved = false;
    for (std::uint32_t f = 1; f < frames; ++f) {
        for (auto& v : frame_p) v.reset();
        for (std::size_t li = 0; li < g.layers.size(); ++li) {
            Layer& l = g.layers[li];
            const LayerBuild& lb = *built[li];
            const std::size_t ppg = l.style.segments + 1;
            Vec3* out = l.cache.offsets.data() + std::size_t{f} * l.guides.size() * ppg;
            for (std::size_t gi = 0; gi < lb.guide_curves.size() && gi < l.guides.size(); ++gi) {
                const Curve& c = lb.curves[lb.guide_curves[gi]];
                const PointSource& s = sources[c.source];
                if (!frame_p[c.source]) {
                    auto p = sample_at(a, s.geom, s.p, std::min(f, s.geom.headers[s.p].samples - 1));
                    if (!p) return p.error();
                    if (p->extent != 3 || p->count() != s.cvs)
                        return bad(std::format("frame {}: P changes its point count ({} to {}); only fixed topology animates", f, s.cvs, p->count()));
                    frame_p[c.source] = std::move(*p);
                }
                const Values& p = *frame_p[c.source];
                cv.clear();
                for (std::size_t k = c.first_cv; k < c.first_cv + c.cvs; ++k) {
                    const Vec3 local{static_cast<float>(p.at(k, 0)), static_cast<float>(p.at(k, 1)), static_cast<float>(p.at(k, 2))};
                    cv.push_back(apply(s.world, local) * opt.scale);
                }
                const std::vector<Vec3> pts = resample_curve(evaluate(cv, s.type, s.basis), static_cast<std::uint32_t>(ppg));
                for (std::size_t k = 0; k < ppg && k < pts.size(); ++k) {
                    const Vec3 d = pts[k] - l.guides[gi].points[k];
                    if (!(std::isfinite(d.x) && std::isfinite(d.y) && std::isfinite(d.z))) return bad(std::format("frame {}: a non-finite point", f));
                    out[gi * ppg + k] = d;
                    moved = moved || dot(d, d) > 1e-12f;
                }
            }
        }
    }
    if (!moved) { // samples that never move: a still groom
        for (Layer& l : g.layers) l.cache = {};
        return {};
    }
    rep.frames = frames;
    rep.fps = static_cast<float>(fps);
    return {};
}

} // namespace

Result<Groom> import_alembic_groom(std::span<const std::uint8_t> bytes, const AlembicImport& options, AlembicReport* report,
                                   std::string name) {
    static constexpr std::uint8_t kHdf5[8] = {0x89, 'H', 'D', 'F', '\r', '\n', 0x1a, '\n'};
    if (bytes.size() >= 8 && std::memcmp(bytes.data(), kHdf5, 8) == 0)
        return make_error(ErrorCode::Unsupported, "alembic: an HDF5 Alembic file; re-export it as Ogawa (the default since Alembic 1.5)");
    if (bytes.size() < 16 || std::memcmp(bytes.data(), "Ogawa", 5) != 0) return bad("not an Alembic (Ogawa) file");
    if (bytes[5] != 0xff) return bad("the file was not closed after writing");
    if (!(options.scale > 0) || !std::isfinite(options.scale)) return make_error(ErrorCode::InvalidArgument, "alembic: scale must be positive");
    Archive a{Ogawa(bytes), {}};
    const auto root_pos = a.ogawa.u64(8);
    auto root = a.ogawa.group(root_pos ? *root_pos : 0);
    if (!root) return root.error();
    if (root->size() < 6 || !is_data((*root)[0]) || !is_data((*root)[1]) || is_data((*root)[2]) || !is_data((*root)[5]))
        return bad("not an Alembic archive");
    // Indexed metadata: entry 0 is empty, then (size byte, text) pairs.
    a.indexed_meta.emplace_back();
    auto im = a.ogawa.data((*root)[5]);
    if (!im) return im.error();
    {
        Cursor c(*im);
        while (!c.done()) {
            std::uint8_t n = 0;
            std::string m;
            if (!c.take(&n, 1) || !c.text(n, m)) return bad("indexed metadata is cut short");
            a.indexed_meta.push_back(std::move(m));
        }
    }
    // ADR-2312: time samplings (root child 4): per entry u32 max sample, f64 time per cycle,
    // u32 sample count and that many f64 times.
    if (auto ts = a.ogawa.data((*root)[4]); ts) {
        Cursor c(*ts);
        while (!c.done() && a.time_samplings.size() < 4096) {
            std::uint32_t max_sample = 0, n = 0;
            TimeSampling t;
            if (!c.take(&max_sample, 4) || !c.take(&t.per_cycle, 8) || !c.take(&n, 4) || n > 1000000) break;
            t.times.resize(n);
            if (n && !c.take(t.times.data(), std::size_t{n} * 8)) break;
            a.time_samplings.push_back(std::move(t));
        }
    }
    AlembicReport local;
    AlembicReport& rep = report ? *report : local;
    rep = {};
    Walker w{a, options, rep, {}, {}, 0};
    if (auto r = w.object((*root)[2], "ABC", {}, identity(), 0); !r) return r.error();
    Groom g;
    g.name = name.empty() ? "Alembic" : std::move(name);
    std::vector<LayerBuild*> built;
    for (auto& [key, lb] : w.layers) {
        if (lb.curves.empty()) continue;
        auto l = build_layer(lb, options);
        if (!l) return l.error();
        g.layers.push_back(std::move(*l));
        built.push_back(&lb);
    }
    if (options.animation)
        if (auto r = bake_guide_caches(a, w.sources, built, g, options, rep); !r) return r.error();
    if (g.layers.empty()) return make_error(ErrorCode::NotFound, "alembic: the file has no usable curves");
    if (auto v = validate(g); !v) return v.error();
    return g;
}

} // namespace gamut::groom
