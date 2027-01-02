// MIMIC wardrobe review (developer tool, not built by CMake; see README.md), ADR-1700.
// mimic_wardrobe OUT_DIR [presets=a,b (or DESIGN.gbody files)] [outfits=casual,winter] [poses=a_pose,squat] [drape=1] [dump=1]
//                [correct=0|1|2]  pose correctives: 0 none, 1 skin and garments (ADR-1701), 2 skin only
// Dresses each preset body in each outfit, then for each pose skins the dressed body and counts the
// garment vertices inside the skin (mimic::cloth_penetration). Prints one row per case and, with
// dump=1, writes NAME.bin / NAME.parts for render.py (posed positions). An outfit that is not a
// preset is a '+'-joined list of garment names: outfits=skirt,dress,dress+robe+belt (ADR-2430).
// Poses include "seated" (both thighs turned 86 degrees forward, the issue #36 check).
#include "gamut/anatomy/mimic.hpp"

#include <cstdio>
#include <algorithm>
#include <fstream>
#include <iterator>
#include <cstdlib>
#include <string_view>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
namespace mm = gamut::anatomy::mimic;

static std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at <= s.size()) {
        const std::size_t c = std::min(s.find(',', at), s.size());
        if (c > at) out.push_back(s.substr(at, c - at));
        at = c + 1;
    }
    return out;
}

static bool dump(const Body& b, const std::vector<math::Vec3>& X, const std::string& path) {
    FILE* f = std::fopen((path + ".bin").c_str(), "wb");
    if (!f) return false;
    const auto nv = std::uint32_t(X.size());
    std::vector<std::uint32_t> idx;
    for (const BodyPart& p : b.parts)
        if (!p.hidden) idx.insert(idx.end(), b.indices.begin() + p.first_index, b.indices.begin() + p.first_index + p.index_count);
    const auto ni = std::uint32_t(idx.size());
    std::fwrite(&nv, 4, 1, f);
    std::fwrite(&ni, 4, 1, f);
    std::fwrite(X.data(), 12, nv, f);
    std::fwrite(idx.data(), 4, ni, f);
    std::fclose(f);
    FILE* g = std::fopen((path + ".parts").c_str(), "w");
    std::uint32_t first = 0;
    for (const BodyPart& p : b.parts) {
        if (p.hidden) continue;
        std::fprintf(g, "%s %u %u %g %g %g %g\n", p.name.c_str(), first, p.index_count, p.base_color[0], p.base_color[1], p.base_color[2], p.base_color[3]);
        first += p.index_count;
    }
    std::fclose(g);
    return true;
}

int main(int argc, char** argv) {
    if (argc < 2) return std::fprintf(stderr, "usage: mimic_wardrobe OUT_DIR [presets=..] [outfits=..] [poses=..] [drape=1] [dump=1]\n"), 2;
    const std::string out = argv[1];
    std::vector<std::string> presets{"mean"}, outfits{"casual"}, poses{"a_pose"};
    float drape = -1;
    bool dump_on = false;
    int correct = 0;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        const auto e = a.find('=');
        const std::string k = a.substr(0, e), v = e == std::string::npos ? "" : a.substr(e + 1);
        if (k == "presets") presets = split(v);
        else if (k == "outfits") outfits = split(v);
        else if (k == "poses") poses = split(v);
        else if (k == "drape") drape = std::strtof(v.c_str(), nullptr);
        else if (k == "dump") dump_on = v != "0";
        else if (k == "correct") correct = std::atoi(v.c_str());
        else return std::fprintf(stderr, "unknown option %s\n", k.c_str()), 2;
    }
    std::printf("%-12s %-10s %-12s %8s %7s %6s %9s %8s\n", "preset", "outfit", "pose", "checked", "inside", "draped", "move_mm", "ms");
    for (const std::string& pr : presets) {
        mm::Design d;
        std::string name = pr;
        if (pr.ends_with(".gbody")) { // a design file (ADR-2651): named after its file
            std::ifstream in(pr);
            if (!in) return std::fprintf(stderr, "cannot read %s\n", pr.c_str()), 2;
            d = mm::parse_text(std::string{std::istreambuf_iterator<char>(in), {}}).design;
            name = pr.substr(pr.find_last_of('/') + 1);
            name.resize(name.size() - 6);
        } else if (pr != "mean") {
            const mm::Preset* p = mm::find_preset(pr);
            if (!p) return std::fprintf(stderr, "unknown preset %s\n", pr.c_str()), 2;
            d = p->design;
        }
        const Body base = mm::generate(d.resolve());
        for (const std::string& of : outfits) {
            mm::Outfit o = mm::outfit_preset(of);
            // Not a preset: garments joined by '+', each a wear line's garment name ("dress+robe+belt"), ADR-2430.
            if (o.items.empty())
                for (std::size_t at = 0; at <= of.size();) {
                    const std::size_t c = std::min(of.find('+', at), of.size());
                    const std::string_view g(of.data() + at, c - at);
                    if (!mm::parse_outfit_line(o, "wear", std::vector<std::string_view>{g}).empty()) {
                        o.items.clear();
                        break;
                    }
                    at = c + 1;
                }
            if (o.items.empty()) return std::fprintf(stderr, "unknown outfit %s\n", of.c_str()), 2;
            o.texture_size = 0;
            if (drape >= 0)
                for (auto& it : o.items) it.drape = drape;
            Body b = base;
            mm::DressStats st;
            if (!mm::dress(b, o, &st)) return std::fprintf(stderr, "dress failed\n"), 1;
            for (const std::string& po : poses) {
                std::vector<math::Vec3> X = b.positions, N;
                if (po != "rest") {
                    anatomy::PoseEdit seated;
                    for (const char* j : {"UpperLeg.L", "UpperLeg.R"}) seated.turns.push_back({j, {1, 0, 0}, -86.0f});
                    const auto pose = po == "seated" ? anatomy::pose(b, seated) : anatomy::pose(b, po);
                    if (!pose) return std::fprintf(stderr, "unknown pose %s\n", po.c_str()), 2;
                    if (correct == 0) anatomy::skin(b, *pose, X, N);
                    else {
                        Body c = b;
                        if (correct == 2) c.corrective_source.clear(); // garments without correctives
                        mm::skin_corrected(c, *pose, X, N);
                    }
                }
                const mm::ClothPenetration cp = mm::cloth_penetration(b, X);
                std::printf("%-12s %-10s %-12s %8u %7u %6u %9.1f %8.0f\n", name.c_str(), of.c_str(), po.c_str(), cp.checked, cp.inside, st.draped,
                            double(st.drape_max_mm), st.ms);
                if (dump_on) dump(b, X, out + "/" + name + "_" + of + "_" + po);
            }
        }
    }
    return 0;
}
