// SPDX-License-Identifier: Apache-2.0
#include "gamut/shadercompiler/shader_compiler.hpp"

#include "gamut/core/build_info.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/log.hpp"

#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <SPIRV/GlslangToSpv.h>
#include <spirv_glsl.hpp>
#include <spirv_msl.hpp>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>
#include <regex>
#include <stdexcept>
#include <sstream>
#include <utility>
#include <vector>

namespace gamut::shadercompiler {
namespace {

void ensure_initialized() {
    static std::once_flag once;
    std::call_once(once, [] { glslang::InitializeProcess(); });
}

EShLanguage language(Stage s) {
    switch (s) {
    case Stage::Vertex: return EShLangVertex;
    case Stage::Fragment: return EShLangFragment;
    case Stage::Compute: return EShLangCompute;
    }
    return EShLangFragment;
}

// glslang reports "ERROR: <string>:<line>: '<token>' : <message>"; keep the line and the rest.
void parse_log(const char* log, std::vector<Diagnostic>& out) {
    std::istringstream in(log ? log : "");
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        std::string_view v = line;
        bool error = false;
        for (std::string_view prefix : {"ERROR: ", "WARNING: "}) {
            if (v.starts_with(prefix)) {
                error = prefix == "ERROR: ";
                v.remove_prefix(prefix.size());
            }
        }
        if (!error) continue;
        if (v.find("compilation terminated") != std::string_view::npos) continue;
        if (v.find("compilation errors.") != std::string_view::npos) continue;
        Diagnostic d;
        // "<string>:<line>: rest"
        const auto c1 = v.find(':');
        if (c1 != std::string_view::npos) {
            const auto c2 = v.find(':', c1 + 1);
            if (c2 != std::string_view::npos) {
                std::uint32_t n = 0;
                bool digits = c2 > c1 + 1;
                for (char ch : v.substr(c1 + 1, c2 - c1 - 1)) {
                    if (ch < '0' || ch > '9') {
                        digits = false;
                        break;
                    }
                    n = n * 10 + static_cast<std::uint32_t>(ch - '0');
                }
                if (digits) {
                    d.line = n;
                    v.remove_prefix(c2 + 1);
                }
            }
        }
        while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
        d.message = std::string(v);
        out.push_back(std::move(d));
    }
}

std::vector<std::uint32_t> words_of(const std::vector<std::uint8_t>& bytes) {
    std::vector<std::uint32_t> w(bytes.size() / 4);
    if (!w.empty()) std::memcpy(w.data(), bytes.data(), w.size() * 4);
    return w;
}

ResourceCounts count(const spirv_cross::Compiler& c) {
    const auto res = c.get_shader_resources();
    ResourceCounts r;
    r.samplers = static_cast<std::uint32_t>(res.sampled_images.size() + res.separate_images.size());
    r.storage_textures = static_cast<std::uint32_t>(res.storage_images.size());
    r.storage_buffers = static_cast<std::uint32_t>(res.storage_buffers.size());
    r.uniform_buffers = static_cast<std::uint32_t>(res.uniform_buffers.size());
    return r;
}

// SDL_GPU binds Metal buffers as uniform buffers first, then storage buffers
// ([[buffer(uniforms + i)]]), but SPIR-V numbers storage buffers after the textures of their
// set. Renumber them so the MSL matches SDL's layout; textures already line up (sampled, then
// storage). The offline generator gets the same result from GAMUT_MSL bindings in the sources.
void remap_metal_storage_buffers(spirv_cross::CompilerMSL& msl) {
    const auto res = msl.get_shader_resources();
    std::vector<std::pair<std::uint32_t, spirv_cross::ID>> buffers;
    for (const auto& b : res.storage_buffers) buffers.emplace_back(msl.get_decoration(b.id, spv::DecorationBinding), b.id);
    std::sort(buffers.begin(), buffers.end());
    const auto uniforms = static_cast<std::uint32_t>(res.uniform_buffers.size());
    for (std::size_t i = 0; i < buffers.size(); ++i)
        msl.set_decoration(buffers[i].second, spv::DecorationBinding, uniforms + static_cast<std::uint32_t>(i));
}

// GLSL ES 3.00 from SPIR-V compiled with GAMUT_ESSL=1, with the conventions of
// tools/shaders/compile_shaders.py (essl_from_spirv) that the GLES backend parses.
std::string essl_from_spirv(const std::vector<std::uint32_t>& words, Stage stage) {
    spirv_cross::CompilerGLSL glsl(words);
    const auto res = glsl.get_shader_resources();
    if (!res.storage_buffers.empty() || !res.storage_images.empty() || !res.separate_images.empty() ||
        !res.separate_samplers.empty())
        throw std::runtime_error("GLSL ES 3.00 has no storage buffers, storage images or separate samplers "
                                 "(read buffers through a vx_storage<N> usampler2D under GAMUT_ESSL)");
    spirv_cross::CompilerGLSL::Options o;
    o.es = true;
    o.version = 300;
    const bool vertex = stage == Stage::Vertex;
    if (vertex) {
        o.vertex.fixup_clipspace = true;
        o.vertex.flip_vert_y = true;
    }
    glsl.set_common_options(o);
    for (const auto& r : vertex ? res.stage_outputs : res.stage_inputs)
        glsl.set_name(r.id, std::format("vx_io_{}", glsl.get_decoration(r.id, spv::DecorationLocation)));
    const std::string prefix = vertex ? "vs_" : "fs_";
    std::string header;
    static const std::regex storage_name(R"(vx_storage(\d+)(_\w*)?)");
    for (const auto& r : res.sampled_images) {
        const std::string name = prefix + r.name;
        std::smatch m;
        if (std::regex_match(r.name, m, storage_name)) header += std::format("//! storage {} {}\n", m[1].str(), name);
        else header += std::format("//! sampler {} {}\n", glsl.get_decoration(r.id, spv::DecorationBinding), name);
        glsl.set_name(r.id, name);
    }
    for (const auto& r : res.uniform_buffers) {
        const std::string name = prefix + glsl.get_name(r.base_type_id);
        header += std::format("//! ubo {} {}\n", glsl.get_decoration(r.id, spv::DecorationBinding), name);
        glsl.set_name(r.base_type_id, name);
    }
    std::string text = glsl.compile();
    const auto eol = text.find('\n');
    text.insert(eol == std::string::npos ? text.size() : eol + 1, header);
    return text;
}


std::atomic<std::uint64_t> g_hits{0}, g_compiles{0}, g_writes{0}, g_rejected{0};

Result<CompiledShader> compile_uncached(std::string_view source, Stage stage, const CompileOptions& options,
                                        std::vector<Diagnostic>* diagnostics) {
    g_compiles.fetch_add(1, std::memory_order_relaxed);
    ensure_initialized();
    const EShLanguage lang = language(stage);
    const std::string text(source);
    std::vector<Diagnostic> diags;
    auto fail = [&](const char* what) -> Error {
        std::string msg = std::format("{}: {}", options.name, what);
        for (const Diagnostic& d : diags)
            msg += d.line ? std::format("\n{}:{}: {}", options.name, d.line, d.message) : std::format("\n{}: {}", options.name, d.message);
        if (diagnostics) *diagnostics = diags;
        return Error{ErrorCode::InvalidArgument, std::move(msg)};
    };
    // GLSL -> SPIR-V words with `extra` defines on top of the options'; empty on failure (`what`
    // and `diags` say why).
    const char* what = nullptr;
    auto to_spirv = [&](std::string_view extra) {
        std::vector<std::uint32_t> words;
        glslang::TShader shader(lang);
        const char* strings[] = {text.c_str()};
        const char* names[] = {options.name.c_str()};
        shader.setStringsWithLengthsAndNames(strings, nullptr, names, 1);
        std::string preamble;
        for (const auto& [k, v] : options.defines) preamble += std::format("#define {} {}\n", k, v);
        preamble += extra;
        shader.setPreamble(preamble.c_str());
        shader.setEnvInput(glslang::EShSourceGlsl, lang, glslang::EShClientVulkan, 100);
        shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_0);
        shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_0);
        shader.setEntryPoint("main");
        const auto messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules);
        if (!shader.parse(GetDefaultResources(), 450, ENoProfile, false, false, messages)) {
            parse_log(shader.getInfoLog(), diags);
            what = "compile failed";
            return words;
        }
        glslang::TProgram program;
        program.addShader(&shader);
        if (!program.link(messages)) {
            parse_log(program.getInfoLog(), diags);
            what = "link failed";
            return words;
        }
        glslang::SpvOptions spv;
        spv.disableOptimizer = true;
        glslang::GlslangToSpv(*program.getIntermediate(lang), words, &spv);
        if (words.empty()) what = "SPIR-V generation failed";
        return words;
    };
    const std::vector<std::uint32_t> words = to_spirv({});
    if (words.empty()) return fail(what);

    CompiledShader out;
    out.spirv.resize(words.size() * 4);
    std::memcpy(out.spirv.data(), words.data(), out.spirv.size());
    try {
        spirv_cross::CompilerMSL msl(words);
        out.counts = count(msl);
        if (options.want_msl) {
            spirv_cross::CompilerMSL::Options mo;
            mo.set_msl_version(2, 1);
            mo.enable_decoration_binding = true; // same as tools/shaders/compile_shaders.py
            msl.set_msl_options(mo);
            remap_metal_storage_buffers(msl);
            out.msl = msl.compile();
        }
    } catch (const std::exception& e) {
        diags.push_back({0, e.what()});
        return fail("MSL translation failed");
    }
    if (options.want_essl && stage != Stage::Compute) {
        const std::vector<std::uint32_t> es_words = to_spirv("#define GAMUT_ESSL 1\n");
        if (es_words.empty()) return fail(what);
        try {
            out.glsl_es = essl_from_spirv(es_words, stage);
        } catch (const std::exception& e) {
            diags.push_back({0, e.what()});
            return fail("GLSL ES translation failed");
        }
    }
    if (diagnostics) diagnostics->clear();
    return out;
}

// ---- disk cache ----

// Bump when compile_uncached's output changes in a way the engine version would not capture.
constexpr std::uint32_t kCacheFormat = 1;
constexpr char kMagic[4] = {'V', 'X', 'S', 'C'};

std::mutex g_cache_mutex;
bool g_cache_resolved = false;
bool g_cache_trimmed = false;
std::filesystem::path g_cache_dir;
std::atomic<std::uint64_t> g_cache_limit{kShaderCacheLimitBytes};
std::atomic<std::uint64_t> g_written_since_trim{0};
std::mutex g_trim_mutex; // one trimming pass at a time; other writers skip rather than wait
std::vector<std::filesystem::path> g_read_only_dirs; // guarded by g_cache_mutex
thread_local std::filesystem::path t_bake_dir;      // ScopedBakeDirectory
std::atomic<std::uint64_t> g_baked_hits{0};

std::filesystem::path default_cache_dir() {
    if (const char* e = std::getenv("GAMUT_SHADER_CACHE")) {
        const std::string_view v(e);
        if (v == "off" || v == "0" || v == "none") return {};
        if (!v.empty()) return std::filesystem::path(v);
    }
#if defined(_WIN32)
    if (const char* local = std::getenv("LOCALAPPDATA"); local && *local) return std::filesystem::path(local) / "Gamut" / "Cache" / "shaders";
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"); home && *home) return std::filesystem::path(home) / "Library" / "Caches" / "Gamut" / "shaders";
#elif defined(__ANDROID__)
    return {};
#else
    if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) return std::filesystem::path(xdg) / "gamut" / "shaders";
    if (const char* home = std::getenv("HOME"); home && *home) return std::filesystem::path(home) / ".cache" / "gamut" / "shaders";
#endif
    return {};
}

// Removes the least recently used entries (oldest file time) until the folder is under the limit.
void trim(const std::filesystem::path& dir) {
    const std::uint64_t limit = g_cache_limit.load(std::memory_order_relaxed);
    struct Entry {
        std::filesystem::path path;
        std::filesystem::file_time_type time;
        std::uint64_t size;
    };
    std::vector<Entry> entries;
    std::uint64_t total = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".vxsc") continue;
        std::error_code e2;
        const auto size = it->file_size(e2);
        const auto time = it->last_write_time(e2);
        if (e2) continue;
        entries.push_back({it->path(), time, size});
        total += size;
    }
    if (total <= limit) return;
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.time < b.time; });
    for (const Entry& e : entries) {
        if (total <= limit) break;
        if (std::filesystem::remove(e.path, ec)) total -= e.size;
    }
}

std::filesystem::path active_cache_dir() {
    std::lock_guard lock(g_cache_mutex);
    if (!g_cache_resolved) {
        g_cache_dir = default_cache_dir();
        g_cache_resolved = true;
    }
    if (!g_cache_dir.empty() && !g_cache_trimmed) {
        g_cache_trimmed = true;
        g_written_since_trim.store(0, std::memory_order_relaxed);
        trim(g_cache_dir);
    }
    return g_cache_dir;
}

struct Key {
    std::uint64_t a{0}, b{0};
    std::string material; // everything hashed, kept to rule out collisions on read
};

Key cache_key(std::string_view source, Stage stage, const CompileOptions& o) {
    Key k;
    std::string& m = k.material;
    m = std::format("gamut-shader-cache {}\n{}\n{}\nstage {}\nmsl {}\nessl {}\nname {}\n", kCacheFormat, build::version(), build::git_revision(),
                    static_cast<int>(stage), o.want_msl ? 1 : 0, o.want_essl ? 1 : 0, o.name);
    for (const auto& [n, v] : o.defines) m += std::format("define {}={}\n", n, v);
    m += std::format("source {}\n", source.size());
    m.append(source);
    k.a = fnv1a64(m);
    k.b = fnv1a64(m, 0x9e3779b97f4a7c15ull);
    return k;
}

void put_u32(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void put_blob(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> bytes) {
    put_u32(out, bytes.size());
    out.insert(out.end(), bytes.begin(), bytes.end());
}
std::span<const std::uint8_t> as_bytes(std::string_view s) { return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()}; }

std::vector<std::uint8_t> encode(const Key& k, const CompiledShader& s) {
    std::vector<std::uint8_t> out(kMagic, kMagic + 4);
    put_u32(out, kCacheFormat);
    put_blob(out, as_bytes(k.material));
    put_u32(out, s.counts.samplers);
    put_u32(out, s.counts.storage_textures);
    put_u32(out, s.counts.storage_buffers);
    put_u32(out, s.counts.uniform_buffers);
    put_blob(out, s.spirv);
    put_blob(out, as_bytes(s.msl));
    put_blob(out, as_bytes(s.glsl_es));
    const std::uint64_t sum = fnv1a64(std::span<const std::uint8_t>(out));
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(sum >> (8 * i)));
    return out;
}

// False for anything that is not a complete entry for exactly this key.
bool decode(std::span<const std::uint8_t> in, const Key& k, CompiledShader& s) {
    if (in.size() < 4 + 4 + 8 || std::memcmp(in.data(), kMagic, 4) != 0) return false;
    const std::size_t body = in.size() - 8;
    std::uint64_t sum = 0;
    for (int i = 0; i < 8; ++i) sum |= static_cast<std::uint64_t>(in[body + static_cast<std::size_t>(i)]) << (8 * i);
    if (sum != fnv1a64(in.first(body))) return false;
    std::size_t at = 4;
    bool ok = true;
    auto u32 = [&]() -> std::uint32_t {
        if (at + 4 > body) {
            ok = false;
            return 0;
        }
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(in[at + static_cast<std::size_t>(i)]) << (8 * i);
        at += 4;
        return v;
    };
    auto blob = [&]() -> std::span<const std::uint8_t> {
        const std::uint32_t n = u32();
        if (!ok || n > body - at) {
            ok = false;
            return {};
        }
        auto r = in.subspan(at, n);
        at += n;
        return r;
    };
    if (u32() != kCacheFormat) return false;
    const auto material = blob();
    if (!ok || material.size() != k.material.size() || std::memcmp(material.data(), k.material.data(), material.size()) != 0) return false;
    s.counts.samplers = u32();
    s.counts.storage_textures = u32();
    s.counts.storage_buffers = u32();
    s.counts.uniform_buffers = u32();
    const auto spirv = blob();
    const auto msl = blob();
    const auto essl = blob();
    if (!ok || at != body) return false;
    if (spirv.size() < 20 || spirv.size() % 4 != 0 || spirv[0] != 0x03 || spirv[1] != 0x02 || spirv[2] != 0x23 || spirv[3] != 0x07) return false;
    s.spirv.assign(spirv.begin(), spirv.end());
    s.msl.assign(msl.begin(), msl.end());
    s.glsl_es.assign(essl.begin(), essl.end());
    return true;
}

} // namespace

Result<CompiledShader> compile_glsl(std::string_view source, Stage stage, const CompileOptions& options,
                                    std::vector<Diagnostic>* diagnostics) {
    const bool baking = !t_bake_dir.empty();
    const std::filesystem::path dir = baking ? t_bake_dir : active_cache_dir();
    std::vector<std::filesystem::path> layers;
    if (!baking) {
        std::lock_guard lock(g_cache_mutex);
        layers = g_read_only_dirs;
    }
    if (dir.empty() && layers.empty()) return compile_uncached(source, stage, options, diagnostics);
    const Key key = cache_key(source, stage, options);
    const std::string file_name = std::format("{:016x}{:016x}.vxsc", key.a, key.b);
    const std::filesystem::path file = dir.empty() ? std::filesystem::path{} : dir / file_name;
    std::error_code ec;
    if (!dir.empty() && std::filesystem::is_regular_file(file, ec)) {
        if (auto bytes = fs::read_binary(file, 64ull << 20)) {
            CompiledShader cached;
            if (decode(*bytes, key, cached)) {
                g_hits.fetch_add(1, std::memory_order_relaxed);
                // Mark it recently used so trimming removes entries nobody loads any more first.
                std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now(), ec);
                if (diagnostics) diagnostics->clear();
                return cached;
            }
            g_rejected.fetch_add(1, std::memory_order_relaxed);
            GAMUT_LOG_WARN("render", "shader cache: discarding damaged entry {}", file.string());
            std::filesystem::remove(file, ec);
        }
    }
    // Read-only layers (ADR-1529): an export's baked cache. Never modified.
    for (const std::filesystem::path& layer : layers) {
        const std::filesystem::path baked = layer / file_name;
        if (!std::filesystem::is_regular_file(baked, ec)) continue;
        auto bytes = fs::read_binary(baked, 64ull << 20);
        if (!bytes) continue;
        CompiledShader cached;
        if (decode(*bytes, key, cached)) {
            g_hits.fetch_add(1, std::memory_order_relaxed);
            g_baked_hits.fetch_add(1, std::memory_order_relaxed);
            if (diagnostics) diagnostics->clear();
            return cached;
        }
        g_rejected.fetch_add(1, std::memory_order_relaxed);
        GAMUT_LOG_WARN("render", "shader cache: skipping damaged baked entry {}", baked.string());
    }
    auto compiled = compile_uncached(source, stage, options, diagnostics);
    if (compiled && !dir.empty()) {
        std::filesystem::create_directories(dir, ec);
        const auto bytes = encode(key, *compiled);
        if (auto st = fs::write_atomic(file, bytes); st) {
            g_writes.fetch_add(1, std::memory_order_relaxed);
            // Trim again once this process has added an eighth of the limit, so a long session
            // (hot reload, many materials) stays near the cap instead of only at startup.
            const std::uint64_t written = g_written_since_trim.fetch_add(bytes.size(), std::memory_order_relaxed) + bytes.size();
            if (!baking && written > g_cache_limit.load(std::memory_order_relaxed) / 8) {
                std::unique_lock trim_lock(g_trim_mutex, std::try_to_lock);
                if (trim_lock.owns_lock()) {
                    g_written_since_trim.store(0, std::memory_order_relaxed);
                    trim(dir);
                }
            }
        }
        // A read-only or full disk only costs the cache, never the compile.
    }
    return compiled;
}

void set_cache_directory(std::filesystem::path dir) {
    std::lock_guard lock(g_cache_mutex);
    g_cache_dir = std::move(dir);
    g_cache_resolved = true;
    g_cache_trimmed = false;
}

std::filesystem::path cache_directory() { return active_cache_dir(); }

void set_read_only_cache_directories(std::vector<std::filesystem::path> dirs) {
    std::lock_guard lock(g_cache_mutex);
    g_read_only_dirs = std::move(dirs);
}

std::vector<std::filesystem::path> read_only_cache_directories() {
    std::lock_guard lock(g_cache_mutex);
    return g_read_only_dirs;
}

ScopedBakeDirectory::ScopedBakeDirectory(std::filesystem::path dir) : previous_(std::move(t_bake_dir)) { t_bake_dir = std::move(dir); }
ScopedBakeDirectory::~ScopedBakeDirectory() { t_bake_dir = std::move(previous_); }

void set_cache_limit(std::uint64_t bytes) { g_cache_limit.store(bytes ? bytes : kShaderCacheLimitBytes, std::memory_order_relaxed); }

CacheStats cache_stats() noexcept {
    return {g_hits.load(std::memory_order_relaxed), g_compiles.load(std::memory_order_relaxed), g_writes.load(std::memory_order_relaxed),
            g_rejected.load(std::memory_order_relaxed), g_baked_hits.load(std::memory_order_relaxed)};
}

void reset_cache_stats() noexcept {
    g_hits = 0;
    g_compiles = 0;
    g_writes = 0;
    g_rejected = 0;
    g_baked_hits = 0;
}

Result<ResourceCounts> reflect(const std::vector<std::uint8_t>& spirv) {
    if (spirv.size() < 20 || spirv.size() % 4 != 0) return make_error(ErrorCode::InvalidArgument, "not a SPIR-V module");
    try {
        spirv_cross::Compiler c(words_of(spirv));
        return count(c);
    } catch (const std::exception& e) {
        return make_error(ErrorCode::InvalidArgument, std::format("invalid SPIR-V: {}", e.what()));
    }
}

} // namespace gamut::shadercompiler
