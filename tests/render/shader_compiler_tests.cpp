// SPDX-License-Identifier: Apache-2.0
// Run-time shader compilation (glslang + SPIRV-Cross): every built-in shader compiles and
// reflects to the same resource counts the offline generator embedded, errors carry line numbers.
#include "gamut/core/fs.hpp"
#include "gamut/render/builtin_shaders.hpp"
#include "gamut/render/scene_renderer.hpp"
#include "gamut/shadercompiler/shader_compiler.hpp"

#include "doctest.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <map>
#include <cstdint>
#include <ostream>
#include <span>
#include <cstdlib>
#include <filesystem>
#include <string_view>
#include <vector>

using namespace gamut;
namespace sc = gamut::shadercompiler;

namespace {
// Sorted slot numbers of every `[[buffer(N)]]` / `[[texture(N)]]` attribute in MSL source.
std::vector<int> metal_slots(std::string_view msl, std::string_view tag) {
    std::vector<int> out;
    for (std::size_t p = msl.find(tag); p != std::string_view::npos; p = msl.find(tag, p + 1))
        out.push_back(std::atoi(std::string(msl.substr(p + tag.size(), 4)).c_str()));
    std::sort(out.begin(), out.end());
    return out;
}
// Sorted "//! sampler|ubo|storage" lines of GLSL ES source: the slots the GLES backend binds.
std::vector<std::string> essl_slots(std::string_view essl) {
    std::vector<std::string> out;
    for (std::size_t p = essl.find("//! "); p != std::string_view::npos; p = essl.find("//! ", p + 1))
        out.emplace_back(essl.substr(p, essl.find('\n', p) - p));
    std::sort(out.begin(), out.end());
    return out;
}
} // namespace

TEST_CASE("shader compiler: built-in shaders compile with the generator's resource counts") {
    int compiled = 0;
    for (const auto& b : render::builtin_shaders()) {
        // "<file>#fp16" is the file compiled with GAMUT_FP16 (ADR-0137).
        const std::string_view base = b.name.substr(0, b.name.find('#'));
        const bool fp16 = base.size() != b.name.size();
        const std::filesystem::path file = std::filesystem::path(GAMUT_SHADER_SOURCE_DIR) / std::string(base);
        auto text = fs::read_text(file);
        REQUIRE_MESSAGE(text.ok(), std::string(b.name));
        if (b.stage == rhi::ShaderStage::Compute) {
            // Built-in compute shaders only come from the offline library (the runtime compiler
            // serves surface shaders); they must still compile, with their workgroup size recorded.
            sc::CompileOptions o;
            o.name = std::string(b.name);
            o.want_msl = false;
            auto r = sc::compile_glsl(*text, sc::Stage::Compute, o);
            REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
            CHECK(b.threads[0] * b.threads[1] * b.threads[2] > 0);
            CHECK(b.readwrite_storage_buffers > 0);
            continue;
        }
        const sc::Stage stage = b.stage == rhi::ShaderStage::Vertex ? sc::Stage::Vertex : sc::Stage::Fragment;
        sc::CompileOptions o;
        o.name = std::string(b.name);
        if (fp16) o.defines.push_back({"GAMUT_FP16", "1"});
        o.want_essl = !b.glsl_es.empty();
        auto r = sc::compile_glsl(*text, stage, o);
        REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
        CHECK(r->spirv.size() % 4 == 0);
        CHECK(r->spirv[0] == 0x03); // SPIR-V magic 0x07230203, little endian
        CHECK(r->spirv[3] == 0x07);
        CHECK(r->msl.find("using namespace metal;") != std::string::npos);
        INFO(b.name);
        CHECK(r->counts.samplers == b.samplers);
        CHECK(r->counts.uniform_buffers == b.uniform_buffers);
        CHECK(r->counts.storage_buffers == b.storage_buffers);
        CHECK(r->counts.storage_textures == b.storage_textures);
        // Metal: the run-time compiler's buffer slots match the offline library (SDL_GPU order:
        // uniform buffers, then storage buffers), so surface shaders bind like built-ins.
        CHECK(metal_slots(r->msl, "[[buffer(") == metal_slots(b.msl, "[[buffer("));
        CHECK(metal_slots(r->msl, "[[texture(") == metal_slots(b.msl, "[[texture("));
        // GLES (ADR-0144): the run-time GLSL ES declares the same slots as the offline output.
        if (!b.glsl_es.empty()) {
            CHECK(r->glsl_es.starts_with("#version 300 es\n"));
            CHECK(essl_slots(r->glsl_es) == essl_slots(b.glsl_es));
        }
        auto again = sc::reflect(r->spirv);
        REQUIRE(again.ok());
        CHECK(*again == r->counts);
        ++compiled;
    }
    CHECK(compiled >= 20);
}

TEST_CASE("shader compiler: errors report the line, defines reach the source") {
    const char* src = "#version 450\n"
                      "layout(location = 0) out vec4 o;\n"
                      "void main() {\n"
                      "    o = vec4(undefined_name);\n"
                      "}\n";
    std::vector<sc::Diagnostic> diags;
    sc::CompileOptions o;
    o.name = "broken.frag";
    auto r = sc::compile_glsl(src, sc::Stage::Fragment, o, &diags);
    REQUIRE_FALSE(r.ok());
    REQUIRE_FALSE(diags.empty());
    CHECK(diags[0].line == 4);
    CHECK(diags[0].message.find("undefined_name") != std::string::npos);
    CHECK(r.error().message.find("broken.frag:4:") != std::string::npos);

    const char* uses_define = "#version 450\n"
                              "layout(location = 0) out vec4 o;\n"
                              "void main() { o = vec4(BRIGHTNESS); }\n";
    CHECK_FALSE(sc::compile_glsl(uses_define, sc::Stage::Fragment).ok());
    o.defines = {{"BRIGHTNESS", "0.5"}};
    o.want_msl = false;
    auto ok = sc::compile_glsl(uses_define, sc::Stage::Fragment, o);
    REQUIRE(ok.ok());
    CHECK(ok->msl.empty());
    CHECK_FALSE(sc::reflect({1, 2, 3}).ok());
}

TEST_CASE("shader compiler: surface shaders splice into pbr.frag with their own line numbers") {
    const std::string ok_code = "// tint by height\n"
                                "void surface(SurfaceInput i, inout Surface s) {\n"
                                "    s.base_color *= 0.5 + 0.5 * sin(i.time + i.world_position.y);\n"
                                "    s.emissive += i.params[0].rgb;\n"
                                "}\n";
    sc::CompileOptions o;
    o.name = "glow.vshader";
    auto r = sc::compile_glsl(render::surface_shader_source(ok_code), sc::Stage::Fragment, o);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    const auto* pbr = render::find_builtin_shader("pbr.frag");
    REQUIRE(pbr);
    CHECK(r->counts.samplers == pbr->samplers);
    CHECK(r->counts.uniform_buffers == pbr->uniform_buffers);

    const std::string bad_code = "void surface(SurfaceInput i, inout Surface s) {\n"
                                 "    s.base_color = vec3(1.0);\n"
                                 "    s.glow = 2.0;\n"
                                 "}\n";
    std::vector<sc::Diagnostic> diags;
    auto bad = sc::compile_glsl(render::surface_shader_source(bad_code), sc::Stage::Fragment, o, &diags);
    REQUIRE_FALSE(bad.ok());
    REQUIRE_FALSE(diags.empty());
    CHECK(diags[0].line == 3);
    CHECK(diags[0].message.find("glow") != std::string::npos);

    // Code after the splice keeps the base file's numbering (errors there would point at pbr.frag).
    const std::string src = render::surface_shader_source("");
    CHECK(src.find("#define GAMUT_SURFACE_SHADER 1") != std::string::npos);
    CHECK(render::pbr_fragment_source().find("// GAMUT_SURFACE_CODE") != std::string_view::npos);
    // A surface function is required once the hook is enabled.
    CHECK_FALSE(sc::compile_glsl(src, sc::Stage::Fragment, o).ok());
}

// ADR-0466: every built-in shader embeds a DXIL container for Direct3D 12. dxc signs a container
// only after its validator accepted it, so a non-zero digest means validated DXIL; the program
// header must name the matching shader kind and shader model 6.0.
TEST_CASE("shader compiler: built-in shaders carry validated DXIL for their stage") {
    const auto u32 = [](std::span<const std::uint8_t> d, std::size_t at) {
        return std::uint32_t(d[at]) | std::uint32_t(d[at + 1]) << 8 | std::uint32_t(d[at + 2]) << 16 | std::uint32_t(d[at + 3]) << 24;
    };
    std::size_t count = 0;
    for (const auto& b : render::builtin_shaders()) {
        CAPTURE(b.name);
        const auto d = b.dxil;
        REQUIRE(d.size() > 32);
        CHECK(std::string_view(reinterpret_cast<const char*>(d.data()), 4) == "DXBC");
        CHECK(std::any_of(d.begin() + 4, d.begin() + 20, [](std::uint8_t x) { return x != 0; }));
        CHECK(u32(d, 24) == d.size());
        const std::uint32_t parts = u32(d, 28);
        REQUIRE(32 + 4 * std::size_t(parts) <= d.size());
        bool found = false;
        for (std::uint32_t p = 0; p < parts; ++p) {
            const std::size_t off = u32(d, 32 + 4 * std::size_t(p));
            REQUIRE(off + 12 <= d.size());
            if (std::string_view(reinterpret_cast<const char*>(d.data() + off), 4) != "DXIL") continue;
            found = true;
            const std::uint32_t version = u32(d, off + 8); // (kind << 16) | (major << 4) | minor
            const std::uint32_t kind = b.stage == rhi::ShaderStage::Fragment ? 0u : b.stage == rhi::ShaderStage::Vertex ? 1u : 5u;
            CHECK((version >> 16) == kind);
            CHECK((version & 0xffu) == 0x60u);
        }
        CHECK(found);
        ++count;
    }
    CHECK(count == render::builtin_shaders().size());
}

// ADR-0468: the disk cache. A second compile of the same surface shader (a second project load)
// runs no glslang; every input that changes the output changes the key; damaged entries are
// rejected and recompiled; failures are never stored.
TEST_CASE("shader compiler: disk cache hits on reload, keys on every input, survives damage") {
    const std::filesystem::path previous = sc::cache_directory();
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "gamut_shader_cache_test";
    std::filesystem::remove_all(dir);
    sc::set_cache_directory(dir);
    sc::reset_cache_stats();

    const std::string code = "void surface(SurfaceInput i, inout Surface s) { s.base_color *= 0.25; }\n";
    const std::string src = render::surface_shader_source(code);
    sc::CompileOptions o;
    o.name = "cached.vshader";
    o.want_essl = true;
    auto first = sc::compile_glsl(src, sc::Stage::Fragment, o);
    REQUIRE_MESSAGE(first.ok(), (first.ok() ? "" : first.error().message));
    CHECK(sc::cache_stats().compiles == 1);
    CHECK(sc::cache_stats().writes == 1);
    CHECK(sc::cache_stats().hits == 0);

    // "Second project load": identical output, zero glslang runs.
    auto second = sc::compile_glsl(src, sc::Stage::Fragment, o);
    REQUIRE(second.ok());
    CHECK(sc::cache_stats().compiles == 1);
    CHECK(sc::cache_stats().hits == 1);
    CHECK(second->spirv == first->spirv);
    CHECK(second->msl == first->msl);
    CHECK(second->glsl_es == first->glsl_es);
    CHECK(second->counts.samplers == first->counts.samplers);
    CHECK(second->counts.uniform_buffers == first->counts.uniform_buffers);
    CHECK(second->counts.storage_buffers == first->counts.storage_buffers);
    CHECK(second->counts.storage_textures == first->counts.storage_textures);

    // Every option that changes the output misses.
    sc::CompileOptions no_essl = o;
    no_essl.want_essl = false;
    sc::CompileOptions no_msl = o;
    no_msl.want_msl = false;
    sc::CompileOptions defined = o;
    defined.defines = {{"GAMUT_TEST_DEFINE", "1"}};
    for (const sc::CompileOptions* v : {&no_essl, &no_msl, &defined}) {
        const auto before = sc::cache_stats().compiles;
        auto r = sc::compile_glsl(src, sc::Stage::Fragment, *v);
        REQUIRE(r.ok());
        CHECK(sc::cache_stats().compiles == before + 1);
    }
    CHECK(sc::cache_stats().hits == 1);
    {
        const auto before = sc::cache_stats().compiles;
        REQUIRE(sc::compile_glsl(src + "\n// edited\n", sc::Stage::Fragment, o).ok());
        CHECK(sc::cache_stats().compiles == before + 1);
    }

    // Damage every entry: flip a byte in the middle, truncate, garbage. Each is rejected, deleted
    // and recompiled to the same result.
    std::vector<std::filesystem::path> files;
    for (const auto& e : std::filesystem::directory_iterator(dir)) files.push_back(e.path());
    CHECK(files.size() == 5);
    for (int mode = 0; mode < 3; ++mode) {
        for (const auto& e : std::filesystem::directory_iterator(dir)) {
            auto bytes = fs::read_binary(e.path());
            REQUIRE(bytes.ok());
            std::vector<std::uint8_t> b = *bytes;
            if (mode == 0) b[b.size() / 2] ^= 0x5a;
            if (mode == 1) b.resize(b.size() / 3);
            if (mode == 2) b.assign(40, 0x41);
            REQUIRE(fs::write_atomic(e.path(), b).ok());
        }
        const auto rejected = sc::cache_stats().rejected;
        const auto compiles = sc::cache_stats().compiles;
        auto again = sc::compile_glsl(src, sc::Stage::Fragment, o);
        REQUIRE(again.ok());
        CHECK(again->spirv == first->spirv);
        CHECK(again->glsl_es == first->glsl_es);
        CHECK(sc::cache_stats().rejected == rejected + 1);
        CHECK(sc::cache_stats().compiles == compiles + 1);
        auto hit = sc::compile_glsl(src, sc::Stage::Fragment, o);
        REQUIRE(hit.ok());
        CHECK(sc::cache_stats().compiles == compiles + 1);
    }

    // Failures are not stored: each retry runs glslang again and keeps its diagnostics.
    const std::string bad = render::surface_shader_source("void surface(SurfaceInput i, inout Surface s) { s.nope = 1.0; }\n");
    const auto writes = sc::cache_stats().writes;
    const auto compiles = sc::cache_stats().compiles;
    for (int i = 0; i < 2; ++i) {
        std::vector<sc::Diagnostic> diags;
        CHECK_FALSE(sc::compile_glsl(bad, sc::Stage::Fragment, o, &diags).ok());
        CHECK_FALSE(diags.empty());
    }
    CHECK(sc::cache_stats().compiles == compiles + 2);
    CHECK(sc::cache_stats().writes == writes);

    // An empty directory turns the cache off; an unwritable one only costs the cache.
    sc::set_cache_directory({});
    {
        const auto before = sc::cache_stats();
        REQUIRE(sc::compile_glsl(src, sc::Stage::Fragment, o).ok());
        CHECK(sc::cache_stats().compiles == before.compiles + 1);
        CHECK(sc::cache_stats().hits == before.hits);
    }
    const std::filesystem::path blocker = dir / "not_a_dir";
    REQUIRE(fs::write_atomic(blocker, std::vector<std::uint8_t>{1}).ok());
    sc::set_cache_directory(blocker / "shaders");
    CHECK(sc::compile_glsl(src, sc::Stage::Fragment, o).ok());

    sc::set_cache_directory(previous);
    std::filesystem::remove_all(dir);
}

// ADR-1225: the cache stays under its limit during a session, not only at startup, and evicts
// what nobody loads any more first (a hit refreshes the entry).
TEST_CASE("shader compiler: disk cache trims during a session, least recently used first") {
    const std::filesystem::path previous = sc::cache_directory();
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "gamut_shader_cache_lru_test";
    std::filesystem::remove_all(dir);
    sc::set_cache_directory(dir);
    const auto shader = [](int n) {
        return std::format("#version 450\nlayout(location = 0) out vec4 o;\nvoid main() {{ o = vec4({}.0 / 64.0); }}\n", n);
    };
    const auto compile = [&](int n) {
        sc::CompileOptions o;
        o.name = std::format("lru{}.frag", n);
        auto r = sc::compile_glsl(shader(n), sc::Stage::Fragment, o);
        REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    };
    const auto entries = [&] {
        std::map<std::filesystem::path, std::filesystem::file_time_type> m;
        std::uint64_t total = 0;
        for (const auto& e : std::filesystem::directory_iterator(dir)) {
            m[e.path()] = e.last_write_time();
            total += e.file_size();
        }
        return std::pair{m, total};
    };

    compile(0);
    const auto [one, entry_size] = entries();
    REQUIRE(one.size() == 1);
    const std::filesystem::path first = one.begin()->first;
    // Room for about three entries.
    sc::set_cache_limit(entry_size * 3 + entry_size / 2);
    // Give every write a distinct, increasing file time so the order is not left to clock granularity.
    auto stamp = std::filesystem::file_time_type::clock::now() - std::chrono::hours(1);
    std::filesystem::last_write_time(first, stamp);
    for (int n = 1; n <= 2; ++n) {
        compile(n);
        for (const auto& [path, time] : entries().first)
            if (path != first && time > stamp + std::chrono::minutes(5)) std::filesystem::last_write_time(path, stamp + std::chrono::minutes(n));
    }
    const auto before_hit = entries().first;
    CHECK(before_hit.size() == 3);
    // A hit makes entry 0 the most recently used.
    sc::reset_cache_stats();
    compile(0);
    CHECK(sc::cache_stats().hits == 1);
    CHECK(std::filesystem::last_write_time(first) > stamp + std::chrono::minutes(30));

    // Two more shaders push the folder over the limit; the trim runs in this process and drops the
    // two oldest unused entries (1 and 2), keeping 0.
    compile(3);
    compile(4);
    const auto [after, total] = entries();
    CHECK(total <= entry_size * 3 + entry_size / 2);
    CHECK(after.count(first) == 1);
    for (const auto& [path, time] : before_hit)
        if (path != first) CHECK(after.count(path) == 0);

    sc::set_cache_limit(0);
    sc::set_cache_directory(previous);
    std::filesystem::remove_all(dir);
}

// ADR-1529: an export's baked cache is a read-only layer searched after the writable cache.
TEST_CASE("shader compiler: baked read-only cache layers are used and never modified") {
    const std::filesystem::path previous = sc::cache_directory();
    const auto previous_layers = sc::read_only_cache_directories();
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "gamut_shader_bake_test";
    std::filesystem::remove_all(root);
    const std::filesystem::path baked = root / "baked", user = root / "user";
    const std::string src = render::surface_shader_source("void surface(SurfaceInput i, inout Surface s) { s.base_color *= 0.5; }\n");
    sc::CompileOptions o;
    o.name = "baked.vshader";
    sc::set_cache_directory(user);
    sc::set_read_only_cache_directories({});
    sc::reset_cache_stats();
    {
        // Baking writes only to the bake folder, even with a user cache configured.
        const sc::ScopedBakeDirectory bake(baked);
        REQUIRE(sc::compile_glsl(src, sc::Stage::Fragment, o).ok());
        REQUIRE(sc::compile_glsl(src, sc::Stage::Fragment, o).ok()); // hit in the bake folder
    }
    CHECK(sc::cache_stats().compiles == 1);
    CHECK(sc::cache_stats().writes == 1);
    CHECK_FALSE(std::filesystem::exists(user));
    std::vector<std::filesystem::path> files;
    for (const auto& e : std::filesystem::directory_iterator(baked)) files.push_back(e.path());
    REQUIRE(files.size() == 1);
    const auto stamp = std::filesystem::last_write_time(files[0]);

    // A player with the layer: no compile, no write, nothing touched in the layer.
    sc::set_read_only_cache_directories({baked});
    CHECK(sc::read_only_cache_directories().size() == 1);
    sc::reset_cache_stats();
    auto hit = sc::compile_glsl(src, sc::Stage::Fragment, o);
    REQUIRE(hit.ok());
    CHECK(sc::cache_stats().compiles == 0);
    CHECK(sc::cache_stats().hits == 1);
    CHECK(sc::cache_stats().baked_hits == 1);
    CHECK(sc::cache_stats().writes == 0);
    CHECK(std::filesystem::last_write_time(files[0]) == stamp);
    // A different shader misses the layer and lands in the user cache.
    sc::CompileOptions other = o;
    other.name = "other.vshader";
    REQUIRE(sc::compile_glsl(src, sc::Stage::Fragment, other).ok());
    CHECK(sc::cache_stats().compiles == 1);
    CHECK(sc::cache_stats().writes == 1);
    CHECK(std::filesystem::is_directory(user));

    // A damaged baked entry is skipped (and kept), compiled and cached in the user cache.
    auto bytes = fs::read_binary(files[0]).value();
    bytes[bytes.size() / 2] ^= 0x5a;
    REQUIRE(fs::write_atomic(files[0], bytes).ok());
    sc::reset_cache_stats();
    REQUIRE(sc::compile_glsl(src, sc::Stage::Fragment, o).ok());
    CHECK(sc::cache_stats().baked_hits == 0);
    CHECK(sc::cache_stats().rejected == 1);
    CHECK(sc::cache_stats().compiles == 1);
    CHECK(std::filesystem::exists(files[0]));
    REQUIRE(sc::compile_glsl(src, sc::Stage::Fragment, o).ok()); // now a user-cache hit
    CHECK(sc::cache_stats().compiles == 1);

    // With the writable cache off the layer still serves hits.
    sc::set_cache_directory({});
    {
        const sc::ScopedBakeDirectory bake(baked);
        REQUIRE(sc::compile_glsl(src, sc::Stage::Fragment, other).ok());
    }
    sc::reset_cache_stats();
    REQUIRE(sc::compile_glsl(src, sc::Stage::Fragment, other).ok());
    CHECK(sc::cache_stats().baked_hits == 1);
    CHECK(sc::cache_stats().compiles == 0);

    sc::set_read_only_cache_directories(previous_layers);
    sc::set_cache_directory(previous);
    std::filesystem::remove_all(root);
}
