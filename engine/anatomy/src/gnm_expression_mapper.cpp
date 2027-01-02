// SPDX-License-Identifier: Apache-2.0
// GNM's learned PCA -> OpenXR expression mapper (ADR-2633), run from data/gnm_expression_mapper.bin
// (baked by tools/anatomy/bake_gnm_expression_mapper.py from Google's gnm-expression-mapper-v4).
#include "gamut/anatomy/gnm_head.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace gamut::anatomy::embedded {
std::span<const std::uint8_t> kGnmExpressionMapper();
}

namespace gamut::anatomy::gnm {
namespace {

struct Tensor {
    std::vector<std::uint32_t> dims;
    std::vector<float> f;
    std::vector<std::int32_t> i;
    [[nodiscard]] std::size_t size() const {
        std::size_t n = 1;
        for (auto d : dims) n *= d;
        return n;
    }
};

struct Mapper {
    std::uint32_t inputs{0}, outputs{0};
    std::vector<std::string> names;
    std::map<std::string, Tensor, std::less<>> t;
    std::vector<int> to_engine; // file output k -> expression_names() index (-1 if unknown)

    [[nodiscard]] const Tensor& get(std::string_view name) const {
        auto it = t.find(name);
        if (it == t.end()) throw std::runtime_error("gnm_expression_mapper.bin: missing tensor " + std::string(name));
        return it->second;
    }
};

struct Cursor {
    std::span<const std::uint8_t> d;
    std::size_t at{0};
    void need(std::size_t n) const {
        if (at + n > d.size()) throw std::runtime_error("gnm_expression_mapper.bin: truncated");
    }
    template <class T>
    T get() {
        need(sizeof(T));
        T v;
        std::memcpy(&v, d.data() + at, sizeof(T));
        at += sizeof(T);
        return v;
    }
    std::string str(std::size_t n) {
        need(n);
        std::string s(reinterpret_cast<const char*>(d.data() + at), n);
        at += n;
        return s;
    }
};

Mapper load() {
    Mapper m;
    Cursor c{embedded::kGnmExpressionMapper()};
    if (c.str(8) != "GNMXMAP1") throw std::runtime_error("gnm_expression_mapper.bin: bad magic");
    if (c.get<std::uint32_t>() != 1) throw std::runtime_error("gnm_expression_mapper.bin: unsupported version");
    m.inputs = c.get<std::uint32_t>();
    m.outputs = c.get<std::uint32_t>();
    const auto nn = c.get<std::uint32_t>();
    for (std::uint32_t k = 0; k < nn; ++k) m.names.push_back(c.str(c.get<std::uint16_t>()));
    while (c.at < c.d.size()) {
        std::string name = c.str(c.get<std::uint16_t>());
        const auto dtype = c.get<std::uint32_t>(), ndim = c.get<std::uint32_t>();
        Tensor x;
        for (std::uint32_t k = 0; k < ndim; ++k) x.dims.push_back(c.get<std::uint32_t>());
        const std::size_t n = x.size();
        c.need(n * 4);
        if (dtype == 1) {
            x.i.resize(n);
            std::memcpy(x.i.data(), c.d.data() + c.at, n * 4);
        } else {
            x.f.resize(n);
            std::memcpy(x.f.data(), c.d.data() + c.at, n * 4);
        }
        c.at += n * 4;
        m.t.emplace(std::move(name), std::move(x));
    }
    if (m.inputs != kPcaExpressionCount || m.names.size() != m.outputs)
        throw std::runtime_error("gnm_expression_mapper.bin: dimensions do not match the GNM HEAD");
    const auto engine = expression_names();
    for (const auto& n : m.names) {
        auto it = std::find(engine.begin(), engine.end(), n);
        m.to_engine.push_back(it == engine.end() ? -1 : int(it - engine.begin()));
    }
    return m;
}

const Mapper& mapper() {
    static std::once_flag once;
    static Mapper m;
    std::call_once(once, [] { m = load(); });
    return m;
}

// y = W x (+ b), W stored (out, in) row-major as TFLite's FULLY_CONNECTED keeps it.
std::vector<float> dense(const Mapper& m, std::string_view layer, const std::vector<float>& x, bool relu = false) {
    const Tensor& w = m.get(std::string(layer) + ".w");
    if (w.dims.size() != 2 || w.dims[1] != x.size())
        throw std::runtime_error("gnm_expression_mapper.bin: bad shape for " + std::string(layer));
    const auto bi = m.t.find(std::string(layer) + ".b");
    const std::size_t no = w.dims[0], ni = w.dims[1];
    std::vector<float> y(no);
    for (std::size_t o = 0; o < no; ++o) {
        const float* row = w.f.data() + o * ni;
        double s = bi != m.t.end() ? double(bi->second.f[o]) : 0.0;
        for (std::size_t k = 0; k < ni; ++k) s += double(row[k]) * double(x[k]);
        y[o] = relu ? std::max(0.0f, float(s)) : float(s);
    }
    return y;
}

// LayerNorm as the TFLite graph computes it: var = mean(x^2) - mean(x)^2, epsilon 1e-6 (read off
// the graph's ADD constant and confirmed by the bake tool's forward check), then GELU with the
// tanh approximation (the graph's TANH op; the erf form differs from LiteRT by up to 1e-3).
void norm_gelu(const Mapper& m, std::string_view layer, std::vector<float>& x) {
    const Tensor& g = m.get(std::string(layer) + ".gamma");
    const Tensor& b = m.get(std::string(layer) + ".beta");
    double mean = 0, sq = 0;
    for (float v : x) {
        mean += v;
        sq += double(v) * v;
    }
    mean /= double(x.size());
    const double var = sq / double(x.size()) - mean * mean;
    const double inv = 1.0 / std::sqrt(var + 1e-6);
    constexpr double c = 0.7978845608028654; // sqrt(2 / pi)
    for (std::size_t k = 0; k < x.size(); ++k) {
        const double n = (double(x[k]) - mean) * inv * g.f[k] + b.f[k];
        x[k] = float(0.5 * n * (1.0 + std::tanh(c * (n + 0.044715 * n * n * n))));
    }
}

double sigmoid(double z) { return 1.0 / (1.0 + std::exp(-z)); }

std::vector<float> forward(std::span<const float> pca) {
    const Mapper& m = mapper();
    const Tensor& sl = m.get("slices"); // 4 x [begin, end): three face ranges, then the tongue
    auto in = [&](std::size_t k) {
        const float v = k < pca.size() ? pca[k] : 0.0f;
        return std::isfinite(v) ? v : 0.0f;
    };
    std::vector<float> x;
    for (int r = 0; r < 3; ++r)
        for (int k = sl.i[r * 2]; k < sl.i[r * 2 + 1]; ++k) x.push_back(in(std::size_t(k)));
    std::vector<float> h = dense(m, "dense_0", dense(m, "proj", x));
    norm_gelu(m, "norm_0", h);
    std::vector<float> u = dense(m, "upper_0", h);
    norm_gelu(m, "upper_norm", u);
    u = dense(m, "upper_out", u);
    std::vector<float> l = dense(m, "lower_0", h);
    norm_gelu(m, "lower_norm_0", l);
    l = dense(m, "lower_1", l);
    norm_gelu(m, "lower_norm_1", l);
    l = dense(m, "lower_out", l);
    u.insert(u.end(), l.begin(), l.end());
    const Tensor& gather = m.get("gather");
    const Tensor& scale = m.get("scale");
    std::vector<float> out;
    out.reserve(m.outputs);
    for (std::size_t k = 0; k < gather.i.size(); ++k)
        out.push_back(float(std::clamp(sigmoid(u.at(std::size_t(gather.i[k]))) * scale.f[k], 0.0, 1.0)));
    std::vector<float> q;
    for (int k = sl.i[6]; k < sl.i[7]; ++k) q.push_back(in(std::size_t(k)));
    for (int k = 0; k < 3; ++k) q = dense(m, "tongue_" + std::to_string(k), q, true);
    for (float z : dense(m, "tongue_3", q)) out.push_back(float(sigmoid(z)));
    if (out.size() != m.outputs) throw std::runtime_error("gnm_expression_mapper.bin: output count mismatch");
    return out;
}

} // namespace

std::span<const std::string> expression_mapper_output_names() { return mapper().names; }

std::vector<float> facs_from_pca_mapper(std::span<const float> pca) {
    const Mapper& m = mapper();
    const std::vector<float> raw = forward(pca);
    std::vector<float> out(kExpressionCount, 0.0f);
    for (std::size_t k = 0; k < raw.size(); ++k)
        if (m.to_engine[k] >= 0 && std::size_t(m.to_engine[k]) < out.size()) out[std::size_t(m.to_engine[k])] = raw[k];
    return out;
}

} // namespace gamut::anatomy::gnm
