// SPDX-License-Identifier: Apache-2.0
// MakeHuman-compatible human generator (ADR-0423). The macro weighting follows MakeHuman's
// documented model (makehumancommunity.org "Technical notes on MakeHuman"; MPFB2's macro.json):
// each macro slider is split into weights over its breakpoints and the universal and race targets
// are weighted by the product of their axes.
#include "gamut/human/human.hpp"

#include "gamut/core/json.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>

namespace gamut::human {
using math::Vec2;
using math::Vec3;

namespace {

constexpr float kEpsilon = 1e-4f;

float clamp01(float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.5f; }

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

// Splits on spaces/tabs into at most `n` fields; the last keeps the rest of the line.
std::size_t split(std::string_view line, std::string_view* out, std::size_t n) {
    std::size_t k = 0;
    line = trim(line);
    while (!line.empty() && k < n) {
        if (k == n - 1) {
            out[k++] = line;
            break;
        }
        const std::size_t e = line.find_first_of(" \t");
        out[k++] = line.substr(0, e);
        if (e == std::string_view::npos) break;
        line = trim(line.substr(e));
    }
    return k;
}

bool parse_float(std::string_view s, float& out) {
    // std::from_chars for float is available in GCC 11+, Clang 17+ (libc++) and MSVC.
    const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size() && std::isfinite(out);
}

template <class F>
void for_each_line(std::string_view text, F&& f) {
    std::size_t line_no = 0;
    while (!text.empty()) {
        const std::size_t e = text.find('\n');
        ++line_no;
        if (!f(text.substr(0, e), line_no)) return;
        if (e == std::string_view::npos) break;
        text.remove_prefix(e + 1);
    }
}

// (min, average, max) weights of a 0..1 slider with its average at 0.5.
std::array<float, 3> tri(float x) {
    x = clamp01(x);
    const float lo = std::max(0.0f, 1.0f - 2.0f * x), hi = std::max(0.0f, 2.0f * x - 1.0f);
    return {lo, 1.0f - lo - hi, hi};
}

// (baby, child, young, old) weights: breakpoints at 0, 0.1875, 0.5 and 1 (1, 10, 25, 90 years).
std::array<float, 4> age_weights(float a) {
    a = clamp01(a);
    if (a < 0.1875f) return {1.0f - a / 0.1875f, a / 0.1875f, 0, 0};
    if (a < 0.5f) {
        const float young = (a - 0.1875f) / (0.5f - 0.1875f);
        return {0, 1.0f - young, young, 0};
    }
    const float old = (a - 0.5f) * 2.0f;
    return {0, 0, 1.0f - old, old};
}

} // namespace

// ---- files ----

Result<std::string> read_text_maybe_gz(const fs::Path& path) {
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        if (path.extension() != ".gz") return fs::read_text(path);
        auto bytes = fs::read_binary(path);
        if (!bytes) return std::move(bytes).error();
        auto raw = gunzip(bytes.value());
        if (!raw) return make_error(raw.error().code, path.string() + ": " + raw.error().message);
        return std::string(raw->begin(), raw->end());
    }
    fs::Path gz = path;
    gz += ".gz";
    if (!std::filesystem::exists(gz, ec)) return make_error(ErrorCode::NotFound, "not found: " + path.string());
    return read_text_maybe_gz(gz);
}


// ---- targets -----------------------------------------------------------------------------------

Result<Target> parse_target(std::string_view text) {
    Target t;
    std::string error;
    for_each_line(text, [&](std::string_view line, std::size_t no) {
        line = trim(line);
        if (line.empty() || line.front() == '#') return true;
        std::string_view f[4];
        if (split(line, f, 4) != 4) {
            error = "line " + std::to_string(no) + ": expected 'index dx dy dz'";
            return false;
        }
        std::uint32_t index = 0;
        const auto r = std::from_chars(f[0].data(), f[0].data() + f[0].size(), index);
        Vec3 d;
        // The last field may carry trailing fields (ignored by MakeHuman too).
        std::string_view z = f[3].substr(0, f[3].find_first_of(" \t"));
        if (r.ec != std::errc{} || r.ptr != f[0].data() + f[0].size() || !parse_float(f[1], d.x) || !parse_float(f[2], d.y) ||
            !parse_float(z, d.z)) {
            error = "line " + std::to_string(no) + ": bad number";
            return false;
        }
        t.index.push_back(index);
        t.delta.push_back(d);
        return true;
    });
    if (!error.empty()) return make_error(ErrorCode::ParseError, "target: " + error);
    return t;
}

Result<Target> read_target(const fs::Path& path) {
    auto text = read_text_maybe_gz(path);
    if (!text) return std::move(text).error();
    auto t = parse_target(text.value());
    if (!t) return make_error(t.error().code, path.filename().string() + ": " + t.error().message);
    return t;
}

// ---- macro model -------------------------------------------------------------------------------

float age_years(float age) noexcept {
    age = clamp01(age);
    return age < 0.5f ? 1.0f + 48.0f * age : 25.0f + 130.0f * (age - 0.5f);
}

float age_from_years(float years) noexcept {
    if (!std::isfinite(years)) return 0.5f;
    years = std::clamp(years, 1.0f, 90.0f);
    return years < 25.0f ? (years - 1.0f) / 48.0f : 0.5f + (years - 25.0f) / 130.0f;
}

std::vector<WeightedTarget> macro_targets(const Phenotype& p) {
    static constexpr const char* kGender[2] = {"female", "male"};
    static constexpr const char* kAge[4] = {"baby", "child", "young", "old"};
    static constexpr const char* kLevel[3] = {"min", "average", "max"};
    static constexpr const char* kRace[3] = {"african", "asian", "caucasian"};
    const float g = clamp01(p.gender);
    const float gw[2] = {1.0f - g, g};
    const auto aw = age_weights(p.age);
    const auto mw = tri(p.muscle), ww = tri(p.weight);
    const auto hw = tri(p.height), pw = tri(p.proportions), cw = tri(p.breast_size), fw = tri(p.breast_firmness);
    float race[3] = {std::isfinite(p.african) ? std::max(p.african, 0.0f) : 0.0f,
                     std::isfinite(p.asian) ? std::max(p.asian, 0.0f) : 0.0f,
                     std::isfinite(p.caucasian) ? std::max(p.caucasian, 0.0f) : 0.0f};
    // Summed in double: three weights near FLT_MAX overflowed a float sum to infinity and
    // every race weight became 0 (ADR-1423).
    const double rsum = static_cast<double>(race[0]) + race[1] + race[2];
    for (float& r : race) r = rsum > 0.0 ? static_cast<float>(r / rsum) : 1.0f / 3.0f;

    std::vector<WeightedTarget> out;
    for (int gi = 0; gi < 2; ++gi) {
        for (int ai = 0; ai < 4; ++ai) {
            const float ga = gw[gi] * aw[ai];
            if (ga <= kEpsilon) continue;
            for (int mi = 0; mi < 3; ++mi)
                for (int wi = 0; wi < 3; ++wi) {
                    const float w = ga * mw[mi] * ww[wi];
                    if (w <= kEpsilon) continue;
                    out.push_back({std::string("universal-") + kGender[gi] + "-" + kAge[ai] + "-" + kLevel[mi] + "muscle-" +
                                       kLevel[wi] + "weight",
                                   w});
                }
            for (int ri = 0; ri < 3; ++ri) {
                const float w = ga * race[ri];
                if (w <= kEpsilon) continue;
                out.push_back({std::string(kRace[ri]) + "-" + kGender[gi] + "-" + kAge[ai], w});
            }
            // Height, proportions and breasts, each weighted by gender, age, muscle and weight like
            // the universal targets. "average" levels have no file (no offset); MakeHuman ships no
            // baby proportions or breast targets and no male breast targets.
            for (int mi = 0; mi < 3; ++mi)
                for (int wi = 0; wi < 3; ++wi) {
                    const float gamw = ga * mw[mi] * ww[wi];
                    if (gamw <= kEpsilon) continue;
                    const std::string stem = std::string(kGender[gi]) + "-" + kAge[ai] + "-" + kLevel[mi] + "muscle-" +
                                             kLevel[wi] + "weight-";
                    if (const float w = gamw * hw[0]; w > kEpsilon) out.push_back({stem + "minheight", w});
                    if (const float w = gamw * hw[2]; w > kEpsilon) out.push_back({stem + "maxheight", w});
                    if (ai > 0) {
                        if (const float w = gamw * pw[0]; w > kEpsilon) out.push_back({stem + "uncommonproportions", w});
                        if (const float w = gamw * pw[2]; w > kEpsilon) out.push_back({stem + "idealproportions", w});
                    }
                    if (ai > 0 && gi == 0)
                        for (int ci = 0; ci < 3; ++ci)
                            for (int fi = 0; fi < 3; ++fi) {
                                const float w = gamw * cw[ci] * fw[fi];
                                if ((ci == 1 && fi == 1) || w <= kEpsilon) continue;
                                out.push_back({stem + kLevel[ci] + "cup-" + kLevel[fi] + "firmness", w});
                            }
                }
        }
    }
    return out;
}

// ---- detail modifiers --------------------------------------------------------------------------

Result<std::vector<Modifier>> parse_modifiers(std::string_view text) {
    auto doc = json::parse(text);
    if (!doc) return make_error(ErrorCode::ParseError, "modifiers: " + doc.error().message);
    if (!doc->is_array()) return make_error(ErrorCode::ParseError, "modifiers: expected an array of groups");
    std::vector<Modifier> out;
    for (const json::Value& g : doc->as_array()) {
        const std::string group = g["group"].as_string_or("");
        const json::Value* mods = g.find("modifiers");
        if (group.empty() || !mods || !mods->is_array()) continue;
        for (const json::Value& m : mods->as_array()) {
            const std::string target = m["target"].as_string_or("");
            if (target.empty()) continue; // macro variables
            Modifier mod;
            mod.group = group;
            const std::string lo = m["min"].as_string_or(""), hi = m["max"].as_string_or("");
            if (!lo.empty() && !hi.empty()) {
                mod.name = group + "/" + target + "-" + lo + "|" + hi;
                mod.min_target = target + "-" + lo;
                mod.max_target = target + "-" + hi;
            } else {
                mod.name = group + "/" + target;
                mod.max_target = target;
            }
            out.push_back(std::move(mod));
        }
    }
    return out;
}

std::vector<WeightedTarget> modifier_targets(const Modifier& m, float value) {
    if (!std::isfinite(value)) return {};
    value = std::clamp(value, m.bipolar() ? -1.0f : 0.0f, 1.0f);
    if (std::abs(value) <= kEpsilon) return {};
    if (value < 0.0f) return {{m.min_target, -value}};
    return {{m.max_target, value}};
}

// ---- characters --------------------------------------------------------------------------------

namespace {
constexpr const char* kComplexionFields[] = {"melanin", "pheomelanin", "epidermis", "blood", "oxygenation", "warmth", "olive"};

float* complexion_field(SkinComplexion& c, std::string_view name) noexcept {
    if (name == "melanin") return &c.melanin;
    if (name == "pheomelanin") return &c.pheomelanin;
    if (name == "epidermis") return &c.epidermis_mm;
    if (name == "blood") return &c.blood;
    if (name == "oxygenation") return &c.oxygenation;
    if (name == "warmth") return &c.warmth;
    if (name == "olive") return &c.olive;
    return nullptr;
}
} // namespace

Result<HumanSpec> parse_mhm(std::string_view text) {
    HumanSpec spec;
    std::string error;
    float race[3] = {-1, -1, -1};
    for_each_line(text, [&](std::string_view line, std::size_t no) {
        line = trim(line);
        if (line.empty() || line.front() == '#') return true;
        std::string_view f[3];
        const std::size_t n = split(line, f, 3);
        if (f[0] == "name" && n >= 2) {
            spec.name = std::string(n == 3 ? trim(line.substr(4)) : f[1]);
            return true;
        }
        if (f[0] == "skinComplexion") { // Gamut extension (ADR-0584); MakeHuman skips unknown lines
            float v = 0;
            if (n != 3 || !parse_float(f[2], v)) {
                error = "line " + std::to_string(no) + ": expected 'skinComplexion <field> <value>'";
                return false;
            }
            if (float* field = complexion_field(spec.skin, f[1])) *field = v; // unknown fields: newer file, skipped
            return true;
        }
        if (f[0] != "modifier") return true;
        float v = 0;
        if (n != 3 || !parse_float(f[2], v)) {
            error = "line " + std::to_string(no) + ": expected 'modifier <name> <value>'";
            return false;
        }
        const std::string_view name = f[1];
        const std::size_t slash = name.find('/');
        const std::string_view key = slash == std::string_view::npos ? name : name.substr(slash + 1);
        const bool macro = name.starts_with("macrodetails");
        if (macro && key == "Gender") spec.phenotype.gender = clamp01(v);
        else if (macro && key == "Age") spec.phenotype.age = clamp01(v);
        else if (macro && key == "Muscle") spec.phenotype.muscle = clamp01(v);
        else if (macro && key == "Weight") spec.phenotype.weight = clamp01(v);
        else if (macro && key == "African") race[0] = std::max(v, 0.0f);
        else if (macro && key == "Asian") race[1] = std::max(v, 0.0f);
        else if (macro && key == "Caucasian") race[2] = std::max(v, 0.0f);
        else if (macro && key == "Height") spec.phenotype.height = clamp01(v);
        else if (macro && key == "BodyProportions") spec.phenotype.proportions = clamp01(v);
        else if (name == "breast/BreastSize") spec.phenotype.breast_size = clamp01(v);
        else if (name == "breast/BreastFirmness") spec.phenotype.breast_firmness = clamp01(v);
        else spec.modifiers[std::string(name)] = v; // detail modifiers (and any we do not know, kept)
        return true;
    });
    if (!error.empty()) return make_error(ErrorCode::ParseError, "mhm: " + error);
    if (race[0] >= 0) spec.phenotype.african = race[0];
    if (race[1] >= 0) spec.phenotype.asian = race[1];
    if (race[2] >= 0) spec.phenotype.caucasian = race[2];
    spec.skin = clamp_complexion(spec.skin);
    return spec;
}

std::string write_mhm(const HumanSpec& spec) {
    std::string out = "# Written by Gamut MIMIC (ADR-0423)\nversion v1.1.1\n";
    if (!spec.name.empty()) out += "name " + spec.name + "\n";
    char buf[160];
    const auto line = [&](std::string_view name, float v) {
        std::snprintf(buf, sizeof buf, "modifier %.*s %.6f\n", static_cast<int>(name.size()), name.data(), static_cast<double>(v));
        out += buf;
    };
    const Phenotype& p = spec.phenotype;
    line("macrodetails/Gender", p.gender);
    line("macrodetails/Age", p.age);
    line("macrodetails/African", p.african);
    line("macrodetails/Asian", p.asian);
    line("macrodetails/Caucasian", p.caucasian);
    line("macrodetails-universal/Muscle", p.muscle);
    line("macrodetails-universal/Weight", p.weight);
    line("macrodetails-height/Height", p.height);
    line("macrodetails-proportions/BodyProportions", p.proportions);
    line("breast/BreastSize", p.breast_size);
    line("breast/BreastFirmness", p.breast_firmness);
    for (const auto& [name, v] : spec.modifiers) line(name, v);
    // Only changed fields, so unchanged characters stay plain MakeHuman files.
    SkinComplexion skin = clamp_complexion(spec.skin);
    SkinComplexion defaults;
    for (const char* field : kComplexionFields) {
        const float v = *complexion_field(skin, field);
        if (v == *complexion_field(defaults, field)) continue;
        std::snprintf(buf, sizeof buf, "skinComplexion %s %.6f\n", field, static_cast<double>(v));
        out += buf;
    }
    return out;
}

std::vector<WeightedTarget> spec_targets(const HumanSpec& spec, std::span<const Modifier> modifiers) {
    std::vector<WeightedTarget> all = macro_targets(spec.phenotype);
    for (const auto& [name, value] : spec.modifiers) {
        const auto it = std::find_if(modifiers.begin(), modifiers.end(), [&](const Modifier& m) { return m.name == name; });
        if (it == modifiers.end()) continue;
        for (auto& t : modifier_targets(*it, value)) all.push_back(std::move(t));
    }
    std::sort(all.begin(), all.end(), [](const WeightedTarget& a, const WeightedTarget& b) { return a.name < b.name; });
    std::vector<WeightedTarget> merged;
    for (auto& t : all) {
        if (!merged.empty() && merged.back().name == t.name) merged.back().weight += t.weight;
        else merged.push_back(std::move(t));
    }
    return merged;
}

TargetLibrary::TargetLibrary(fs::Path directory) : dir_(std::move(directory)) {}

Result<const Target*> TargetLibrary::get(std::string_view stem) {
    if (auto it = cache_.find(stem); it != cache_.end()) return static_cast<const Target*>(it->second.get());
    if (stem.empty() || stem.find_first_of("/\\") != std::string_view::npos || stem.find("..") != std::string_view::npos)
        return make_error(ErrorCode::InvalidArgument, "bad target name: " + std::string(stem));
    auto t = read_target(dir_ / (std::string(stem) + ".target"));
    if (!t) return std::move(t).error();
    auto owned = std::make_unique<Target>(std::move(t.value()));
    const Target* ptr = owned.get();
    cache_.emplace(std::string(stem), std::move(owned));
    return ptr;
}

Result<std::vector<Vec3>> apply_targets(std::span<const Vec3> base, TargetLibrary& library,
                                        std::span<const WeightedTarget> targets) {
    std::vector<Vec3> out(base.begin(), base.end());
    for (const WeightedTarget& wt : targets) {
        if (!(std::abs(wt.weight) > 0.0f) || !std::isfinite(wt.weight)) continue;
        auto t = library.get(wt.name);
        if (!t) return std::move(t).error();
        const Target& tg = *t.value();
        for (std::size_t i = 0; i < tg.index.size(); ++i) {
            if (tg.index[i] >= out.size())
                return make_error(ErrorCode::InvalidArgument, wt.name + ": vertex " + std::to_string(tg.index[i]) +
                                                                  " is outside the base mesh");
            out[tg.index[i]] += tg.delta[i] * wt.weight;
        }
    }
    return out;
}

// ---- base mesh ---------------------------------------------------------------------------------

std::vector<std::uint32_t> BaseMesh::faces_in(std::string_view group) const {
    std::vector<std::uint32_t> out;
    for (std::uint32_t i = 0; i < faces.size(); ++i)
        if (group.empty() || groups[faces[i].group] == group) out.push_back(i);
    return out;
}

Result<BaseMesh> parse_obj(std::string_view text) {
    BaseMesh m;
    std::uint32_t group = 0;
    m.groups.emplace_back("default");
    std::string error;
    for_each_line(text, [&](std::string_view line, std::size_t no) {
        line = trim(line);
        if (line.size() < 2 || line.front() == '#') return true;
        const auto bad = [&](const char* what) {
            error = "line " + std::to_string(no) + ": " + what;
            return false;
        };
        if (line.starts_with("v ")) {
            std::string_view f[4];
            Vec3 p;
            if (split(line, f, 4) != 4 || !parse_float(f[1], p.x) || !parse_float(f[2], p.y) ||
                !parse_float(f[3].substr(0, f[3].find_first_of(" \t")), p.z))
                return bad("bad vertex");
            m.positions.push_back(p);
        } else if (line.starts_with("vt ")) {
            std::string_view f[3];
            Vec2 uv;
            if (split(line, f, 3) != 3 || !parse_float(f[1], uv.x) || !parse_float(f[2].substr(0, f[2].find_first_of(" \t")), uv.y))
                return bad("bad texture coordinate");
            m.uvs.push_back(uv);
        } else if (line.starts_with("g ")) {
            const std::string name(trim(line.substr(2)));
            const auto it = std::find(m.groups.begin(), m.groups.end(), name);
            group = static_cast<std::uint32_t>(it - m.groups.begin());
            if (it == m.groups.end()) m.groups.push_back(name);
        } else if (line.starts_with("f ")) {
            BaseMesh::Face face{static_cast<std::uint32_t>(m.corners.size()), 0, group};
            std::string_view rest = trim(line.substr(2));
            while (!rest.empty()) {
                const std::size_t e = rest.find_first_of(" \t");
                const std::string_view tok = rest.substr(0, e);
                rest = e == std::string_view::npos ? std::string_view{} : trim(rest.substr(e));
                const std::size_t s1 = tok.find('/');
                std::int64_t vi = 0, ti = 0;
                bool has_uv = false;
                const std::string_view a = tok.substr(0, s1);
                if (std::from_chars(a.data(), a.data() + a.size(), vi).ec != std::errc{}) return bad("bad face index");
                if (s1 != std::string_view::npos) {
                    const std::string_view b = tok.substr(s1 + 1, tok.find('/', s1 + 1) - s1 - 1);
                    if (!b.empty() && std::from_chars(b.data(), b.data() + b.size(), ti).ec != std::errc{}) return bad("bad uv index");
                    has_uv = !b.empty();
                }
                if (vi < 0) vi += static_cast<std::int64_t>(m.positions.size()) + 1;
                if (ti < 0) ti += static_cast<std::int64_t>(m.uvs.size()) + 1;
                if (vi < 1 || vi > static_cast<std::int64_t>(m.positions.size())) return bad("face index out of range");
                // A written uv index must name a uv: one before the start of the list used to pass
                // and wrapped when narrowed to int32, naming a uv that does not exist (ADR-1421).
                if (has_uv ? ti < 1 || ti > static_cast<std::int64_t>(m.uvs.size()) : ti != 0) return bad("uv index out of range");
                m.corners.push_back({static_cast<std::uint32_t>(vi - 1), static_cast<std::int32_t>(ti - 1)});
                ++face.count;
            }
            if (face.count < 3) return bad("face with fewer than three corners");
            m.faces.push_back(face);
        }
        return true;
    });
    if (!error.empty()) return make_error(ErrorCode::ParseError, "obj: " + error);
    return m;
}

Result<BaseMesh> read_obj(const fs::Path& path) {
    auto text = read_text_maybe_gz(path);
    if (!text) return std::move(text).error();
    return parse_obj(text.value());
}

std::vector<std::uint32_t> face_vertices(const BaseMesh& mesh, std::span<const std::uint32_t> faces) {
    std::vector<std::uint32_t> v;
    for (std::uint32_t f : faces) {
        const auto& face = mesh.faces[f];
        for (std::uint32_t c = 0; c < face.count; ++c) v.push_back(mesh.corners[face.first + c].position);
    }
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    return v;
}

float mesh_height(std::span<const Vec3> positions, std::span<const std::uint32_t> vertices) {
    float lo = 0, hi = 0;
    bool any = false;
    for (std::uint32_t i : vertices) {
        if (i >= positions.size()) continue;
        const float y = positions[i].y;
        lo = any ? std::min(lo, y) : y;
        hi = any ? std::max(hi, y) : y;
        any = true;
    }
    return any ? hi - lo : 0.0f;
}

std::string write_obj(const BaseMesh& mesh, std::span<const Vec3> positions, std::string_view group) {
    const std::vector<std::uint32_t> faces = mesh.faces_in(group);
    std::vector<std::uint32_t> verts = face_vertices(mesh, faces);
    std::vector<std::int64_t> remap(mesh.positions.size(), -1), uv_remap(mesh.uvs.size(), -1);
    std::string out = "# Gamut MIMIC human (ADR-0423), MakeHuman hm08 topology\n";
    char buf[128];
    std::int64_t n = 0;
    for (std::uint32_t v : verts) {
        if (v >= positions.size()) continue;
        remap[v] = ++n;
        std::snprintf(buf, sizeof buf, "v %.6f %.6f %.6f\n", static_cast<double>(positions[v].x), static_cast<double>(positions[v].y),
                      static_cast<double>(positions[v].z));
        out += buf;
    }
    std::int64_t nt = 0;
    for (std::uint32_t f : faces)
        for (std::uint32_t c = 0; c < mesh.faces[f].count; ++c) {
            const std::int32_t t = mesh.corners[mesh.faces[f].first + c].uv;
            if (t < 0 || static_cast<std::size_t>(t) >= mesh.uvs.size() || uv_remap[static_cast<std::size_t>(t)] >= 0) continue;
            uv_remap[static_cast<std::size_t>(t)] = ++nt;
            std::snprintf(buf, sizeof buf, "vt %.6f %.6f\n", static_cast<double>(mesh.uvs[static_cast<std::size_t>(t)].x),
                          static_cast<double>(mesh.uvs[static_cast<std::size_t>(t)].y));
            out += buf;
        }
    if (!group.empty()) out += "g " + std::string(group) + "\n";
    for (std::uint32_t f : faces) {
        out += "f";
        for (std::uint32_t c = 0; c < mesh.faces[f].count; ++c) {
            const auto& corner = mesh.corners[mesh.faces[f].first + c];
            const std::int64_t vi = corner.position < remap.size() ? remap[corner.position] : -1;
            if (vi < 0) continue;
            if (corner.uv >= 0 && static_cast<std::size_t>(corner.uv) < uv_remap.size()) std::snprintf(buf, sizeof buf, " %lld/%lld", static_cast<long long>(vi),
                                              static_cast<long long>(uv_remap[static_cast<std::size_t>(corner.uv)]));
            else std::snprintf(buf, sizeof buf, " %lld", static_cast<long long>(vi));
            out += buf;
        }
        out += "\n";
    }
    return out;
}

// ---- face units ---------------------------------------------------------------------------------

std::span<const char* const> arkit_face_units() {
    static constexpr const char* kNames[] = {
        "browDownLeft", "browDownRight", "browInnerUp", "browOuterUpLeft", "browOuterUpRight", "cheekPuff",
        "cheekSquintLeft", "cheekSquintRight", "eyeBlinkLeft", "eyeBlinkRight", "eyeLookDownLeft", "eyeLookDownRight",
        "eyeLookInLeft", "eyeLookInRight", "eyeLookOutLeft", "eyeLookOutRight", "eyeLookUpLeft", "eyeLookUpRight",
        "eyeSquintLeft", "eyeSquintRight", "eyeWideLeft", "eyeWideRight", "jawForward", "jawLeft", "jawOpen", "jawRight",
        "mouthClose", "mouthDimpleLeft", "mouthDimpleRight", "mouthFrownLeft", "mouthFrownRight", "mouthFunnel",
        "mouthLeft", "mouthLowerDownLeft", "mouthLowerDownRight", "mouthPressLeft", "mouthPressRight", "mouthPucker",
        "mouthRight", "mouthRollLower", "mouthRollUpper", "mouthShrugLower", "mouthShrugUpper", "mouthSmileLeft",
        "mouthSmileRight", "mouthStretchLeft", "mouthStretchRight", "mouthUpperUpLeft", "mouthUpperUpRight",
        "noseSneerLeft", "noseSneerRight", "tongueOut"};
    return kNames;
}

Result<std::vector<FaceUnit>> read_face_units(const fs::Path& dir) {
    std::vector<FaceUnit> out;
    out.reserve(arkit_face_units().size());
    for (const char* name : arkit_face_units()) {
        auto t = read_target(dir / "faceunits" / (std::string(name) + ".target"));
        if (!t) return std::move(t).error();
        out.push_back({name, std::move(t).value()});
    }
    return out;
}

} // namespace gamut::human
