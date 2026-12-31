// MIMIC review dump (developer tool, not built by CMake; see README.md).
// Each argument is NAME=SPEC, where SPEC is a .gbody file path, "seed:N", "preset:ID" or
// slider settings "frame=0.5,waist=-4", optionally followed by "@expr=w,expr=w" to apply
// expressions ("seed:3@eyeBlinkLeft=1"); "~age=N" before any "@" makes the body that age
// ("preset:average_female~age=9"). Writes OUT_DIR/NAME.bin: u32 vertex count, u32 index
// count, float32 xyz positions, u32 triangle indices; and OUT_DIR/NAME.parts: one line per
// material part, "name first count r g b a".
#include "gamut/anatomy/mimic.hpp"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

using namespace gamut::anatomy;
namespace mm = gamut::anatomy::mimic;

static bool dump(const Body& b, const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const auto nv = std::uint32_t(b.positions.size()), ni = std::uint32_t(b.indices.size());
    std::fwrite(&nv, 4, 1, f);
    std::fwrite(&ni, 4, 1, f);
    std::fwrite(b.positions.data(), 12, nv, f);
    std::fwrite(b.indices.data(), 4, ni, f);
    if (std::fclose(f) != 0) return false;
    FILE* g = std::fopen((path.substr(0, path.size() - 4) + ".parts").c_str(), "w");
    if (!g) return false;
    for (const BodyPart& p : b.parts)
        std::fprintf(g, "%s %u %u %g %g %g %g\n", p.name.c_str(), p.first_index, p.index_count, p.base_color[0], p.base_color[1],
                     p.base_color[2], p.base_color[3]);
    return std::fclose(g) == 0;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: mimic_dump OUT_DIR NAME=SPEC...\n");
        return 2;
    }
    const std::string out = argv[1];
    mm::prepare_sliders();
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto eq = arg.find('=');
        if (eq == std::string::npos) return std::fprintf(stderr, "bad argument '%s'\n", argv[i]), 2;
        const std::string name = arg.substr(0, eq), full = arg.substr(eq + 1);
        const auto atp = full.find('@');
        std::string spec = full.substr(0, atp);
        const std::string exprs = atp == std::string::npos ? "" : full.substr(atp + 1);
        float age = 0; // "~age=N" after the spec renders that design as a child (ADR-2490)
        if (const auto ti = spec.find("~age="); ti != std::string::npos)
            age = std::strtof(spec.c_str() + ti + 5, nullptr), spec.resize(ti);
        mm::Design d;
        if (spec.starts_with("seed:")) {
            d = mm::random(std::strtoull(spec.c_str() + 5, nullptr, 10));
        } else if (spec.starts_with("preset:")) {
            const mm::Preset* p = mm::find_preset(spec.substr(7));
            if (!p) return std::fprintf(stderr, "unknown preset '%s'\n", spec.c_str() + 7), 2;
            d = p->design;
        } else if (spec.ends_with(".gbody")) {
            std::ifstream in(spec);
            const std::string text{std::istreambuf_iterator<char>(in), {}};
            const auto r = mm::parse_text(text);
            for (const auto& w : r.warnings) std::fprintf(stderr, "%s: %s\n", spec.c_str(), w.c_str());
            d = r.design;
        } else {
            std::size_t at = 0;
            while (at < spec.size()) {
                const std::size_t comma = std::min(spec.find(',', at), spec.size());
                const std::string kv = spec.substr(at, comma - at);
                const auto e = kv.find('=');
                const int si = e == std::string::npos ? -1 : mm::slider_index(kv.substr(0, e));
                if (si < 0) return std::fprintf(stderr, "unknown slider in '%s'\n", kv.c_str()), 2;
                d.sliders.value[std::size_t(si)] = std::strtof(kv.c_str() + e + 1, nullptr);
                at = comma + 1;
            }
        }
        mm::Params params = d.resolve();
        if (age > 0) params.age_years = age;
        Body body = mm::generate(params);
        if (!exprs.empty()) {
            const std::vector<Expression> ex = expressions(body);
            std::vector<float> w(ex.size(), 0.0f);
            std::size_t at = 0;
            while (at < exprs.size()) {
                const std::size_t comma = std::min(exprs.find(',', at), exprs.size());
                const std::string kv = exprs.substr(at, comma - at);
                const auto e = kv.find('=');
                bool found = false;
                for (std::size_t k = 0; k < ex.size(); ++k)
                    if (ex[k].name == kv.substr(0, e)) w[k] = std::strtof(kv.c_str() + e + 1, nullptr), found = true;
                if (!found) return std::fprintf(stderr, "unknown expression in '%s'\n", kv.c_str()), 2;
                at = comma + 1;
            }
            for (std::size_t k = 0; k < ex.size(); ++k)
                for (std::size_t i = 0; i < ex[k].indices.size(); ++i)
                    body.positions[ex[k].indices[i]] = body.positions[ex[k].indices[i]] + ex[k].position_deltas[i] * w[k];
        }
        if (!dump(body, out + "/" + name + ".bin")) return std::fprintf(stderr, "cannot write %s\n", name.c_str()), 1;
    }
    return 0;
}
