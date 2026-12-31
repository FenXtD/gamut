// SPDX-License-Identifier: Apache-2.0
#include "artifact_harness.hpp"

#include "../gpu_fixture.hpp"
#include "gamut/render/image.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

namespace gamut::artifact {

using namespace gamut::render;

namespace {
constexpr std::uint32_t kRefFactor = 4;

std::filesystem::path out_dir() {
    std::filesystem::path p = std::filesystem::path(GAMUT_TEST_OUTPUT_DIR) / "artifacts";
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    return p;
}

std::string json_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\';
        if (static_cast<unsigned char>(c) < 0x20) continue;
        o += c;
    }
    return o;
}

std::string number(double v) {
    if (!std::isfinite(v)) return "null";
    char b[64];
    std::snprintf(b, sizeof b, "%.6g", v);
    return b;
}

std::mutex g_records_mutex;
std::vector<Record> g_records;

void write_records() {
    std::ostringstream o;
    o << "{\n  \"schema\": \"gamut.artifacts.v1\",\n";
    o << "  \"device\": \"" << json_escape(device_description()) << "\",\n";
    const char* rev = std::getenv("GAMUT_REVISION");
    o << "  \"revision\": \"" << json_escape(rev ? rev : "unknown") << "\",\n";
    o << "  \"records\": [\n";
    for (std::size_t i = 0; i < g_records.size(); ++i) {
        const Record& r = g_records[i];
        o << "    {\"scene\": \"" << json_escape(r.scene) << "\", \"variant\": \"" << json_escape(r.variant)
          << "\", \"preset\": \"" << quality_tier_name(r.config.tier) << "\", \"scale\": " << number(r.config.scale)
          << ", \"metrics\": {";
        bool first = true;
        for (const auto& [k, v] : r.metrics) {
            o << (first ? "" : ", ") << "\"" << json_escape(k) << "\": " << number(v);
            first = false;
        }
        o << "}}" << (i + 1 < g_records.size() ? "," : "") << "\n";
    }
    o << "  ]\n}\n";
    std::ofstream f(out_dir() / "artifacts.json", std::ios::binary | std::ios::trunc);
    f << o.str();
}

std::vector<std::uint8_t> render_rgba(SceneRenderer& sr, const View& v, const SubmitFn& submit, int frame, std::uint32_t w,
                                      std::uint32_t h, FramePerf* perf, bool timing) {
    auto& dev = test::gpu().ctx->device();
    sr.begin(v.camera, v.sun, v.env);
    submit(sr, frame);
    auto target = test::make_target(w, h);
    const auto t0 = std::chrono::steady_clock::now();
    auto cmd = dev.begin_commands();
    const auto st = sr.render(cmd, target, w, h, rhi::Format::RGBA8_UNORM);
    REQUIRE(st.ok());
    cmd.submit_and_wait();
    const auto t1 = std::chrono::steady_clock::now();
    if (perf) {
        perf->wall_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (timing) {
            double sum = 0;
            for (const auto& t : dev.take_gpu_timings()) sum += t.ms;
            perf->gpu_ms = sum; // timings arrive 1-3 frames late; the median over a run is what counts
        }
    }
    auto px = dev.read_texture(target).value();
    dev.destroy(target);
    return px;
}
} // namespace

std::string Config::name() const {
    char b[64];
    std::snprintf(b, sizeof b, "%s@%.2f", std::string(quality_tier_name(tier)).c_str(), static_cast<double>(scale));
    return b;
}

std::vector<Config> configs() {
    // CI default: two configurations (one native, one reduced scale) keep the suite a few minutes
    // on a software rasteriser. GAMUT_ARTIFACT_CONFIGS=full runs every preset at both scales.
    // A comma-separated list such as "medium@0.5,low@1" selects configurations directly.
    const char* sel = std::getenv("GAMUT_ARTIFACT_CONFIGS");
    if (!sel || !*sel) return {{QualityTier::High, 1.0f}, {QualityTier::Low, 0.5f}};
    std::vector<Config> c;
    if (std::string(sel) != "full") {
        std::string list(sel);
        for (std::size_t at = 0; at <= list.size();) {
            const std::size_t end = std::min(list.find(',', at), list.size());
            const std::string item = list.substr(at, end - at);
            at = end + 1;
            const std::size_t sep = item.find('@');
            if (sep == std::string::npos) continue;
            const std::string tier = item.substr(0, sep);
            const float scale = std::strtof(item.c_str() + sep + 1, nullptr);
            for (QualityTier t : {QualityTier::Low, QualityTier::Medium, QualityTier::High, QualityTier::Ultra})
                if (tier == render::quality_tier_name(t) && scale > 0.0f) c.push_back({t, scale});
        }
        REQUIRE_MESSAGE(!c.empty(), "GAMUT_ARTIFACT_CONFIGS: expected full or tier@scale[,tier@scale...]");
        return c;
    }
    for (QualityTier t : {QualityTier::Low, QualityTier::Medium, QualityTier::High, QualityTier::Ultra})
        for (float s : {1.0f, 0.5f}) c.push_back({t, s});
    return c;
}

Rig::Rig(Config config, std::uint32_t width, std::uint32_t height, std::function<void(RenderSettings&)> tweak,
         SceneRendererOptions options)
    : config_(config), w_(width), h_(height) {
    auto& ctx = *test::gpu().ctx;
    if (const char* e = std::getenv("GAMUT_ARTIFACT_REVERSED_Z"); e && std::string_view(e) == "1") options.reversed_z = true;
    auto a = SceneRenderer::create(ctx, options);
    auto b = SceneRenderer::create(ctx);
    REQUIRE(a.ok());
    REQUIRE(b.ok());
    sr_ = std::move(a).value();
    ref_ = std::move(b).value();
    settings_ = RenderSettings::preset(config.tier);
    settings_.render_scale = config.scale;
    settings_.force_lod = 0; // aliasing, not LOD selection, is under test (and the 4x reference would pick finer LODs)
    if (tweak) tweak(settings_);
    ref_settings_ = settings_;
    ref_settings_.render_scale = 1.0f;
    ref_settings_.taa = false;
    ref_settings_.taa_below_scale = 0.0f;
    ref_settings_.temporal_upscale = false;
    ref_settings_.fxaa = false;
    ref_settings_.msaa_samples = 1;
    ref_settings_.sharpen = 0.0f;
    sr_->set_settings(settings_);
    ref_->set_settings(ref_settings_);
    auto& dev = ctx.device();
    timing_ = dev.gpu_timing_supported() && dev.set_gpu_timing(true);
}

Rig::~Rig() {
    if (timing_) (void)test::gpu().ctx->device().set_gpu_timing(false);
}

Frame Rig::step(const View& view, const SubmitFn& submit, int frame) {
    FramePerf p;
    auto px = render_rgba(*sr_, view, submit, frame, w_, h_, &p, timing_);
    perf_.push_back(p);
    return from_rgba8(px, w_, h_);
}

Frame Rig::reference(const View& view, const SubmitFn& submit, int frame) {
    const std::uint32_t rw = w_ * kRefFactor, rh = h_ * kRefFactor;
    // The reference is stateless: every frame starts without history or eye adaptation.
    ref_->reset_history();
    ref_->reset_adaptation();
    auto px = render_rgba(*ref_, view, submit, frame, rw, rh, nullptr, false);
    return downsample_reference(px, rw, rh, kRefFactor);
}

std::vector<Frame> Rig::run(int count, const ViewFn& view, const SubmitFn& submit, int keep_from) {
    std::vector<Frame> out;
    for (int f = 0; f < count; ++f) {
        Frame fr = step(view(f), submit, f);
        if (f >= keep_from) out.push_back(std::move(fr));
    }
    return out;
}

std::map<std::string, double> Rig::path_stats() const {
    std::map<std::string, double> m;
    const auto& st = sr_->stats();
    m["path.taa"] = st.taa ? 1 : 0;
    m["path.temporal_upscale"] = st.temporal_upscale ? 1 : 0;
    m["path.spatial_upscale"] = st.spatial_upscale ? 1 : 0;
    m["path.msaa_samples"] = st.msaa_samples;
    m["path.reversed_z"] = sr_->reversed_z() ? 1 : 0;
    m["path.render_width"] = st.render_width;
    m["path.render_height"] = st.render_height;
    const auto& ds = test::gpu().ctx->device().stats();
    m["mem.texture_mb"] = static_cast<double>(ds.texture_bytes) / (1024.0 * 1024.0);
    m["mem.buffer_mb"] = static_cast<double>(ds.buffer_bytes) / (1024.0 * 1024.0);
    // Frame times: median and worst after the first 4 frames (pipeline creation and first uploads).
    std::vector<double> wall, gpu;
    for (std::size_t i = 4; i < perf_.size(); ++i) {
        wall.push_back(perf_[i].wall_ms);
        if (perf_[i].gpu_ms > 0) gpu.push_back(perf_[i].gpu_ms);
    }
    auto median = [](std::vector<double> v) {
        if (v.empty()) return -1.0;
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    };
    m["perf.wall_ms_median"] = median(wall);
    m["perf.wall_ms_max"] = wall.empty() ? -1.0 : *std::max_element(wall.begin(), wall.end());
    m["perf.gpu_ms_median"] = median(gpu);
    return m;
}

void Rig::save(const std::string& name, const Frame& f) const { save_frame(config_.name() + "_" + name, f); }

void record(const Record& r) {
    std::lock_guard lock(g_records_mutex);
    g_records.push_back(r);
    std::string line = "[artifact] " + r.scene + "/" + r.variant + " " + r.config.name();
    for (const auto& [k, v] : r.metrics)
        if (k.rfind("path.", 0) != 0 && k.rfind("mem.", 0) != 0) line += " " + k + "=" + number(v);
    std::printf("%s\n", line.c_str());
    std::fflush(stdout);
    write_records();
}

void save_frame(const std::string& name, const Frame& f) { save_strip(name, {&f}); }

void save_strip(const std::string& name, const std::vector<const Frame*>& frames) {
    if (frames.empty()) return;
    const std::uint32_t w = frames[0]->w, h = frames[0]->h, gap = 2;
    Image img;
    img.width = static_cast<std::uint32_t>(frames.size()) * (w + gap) - gap;
    img.height = h;
    img.pixels.assign(std::size_t{img.width} * h * 4, 255);
    for (std::size_t k = 0; k < frames.size(); ++k)
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                const auto v = static_cast<std::uint8_t>(std::clamp(frames[k]->display[std::size_t{y} * w + x], 0.0f, 255.0f));
                const std::size_t o = (std::size_t{y} * img.width + k * (w + gap) + x) * 4;
                img.pixels[o] = img.pixels[o + 1] = img.pixels[o + 2] = v;
            }
    std::string file = name;
    for (char& c : file)
        if (c == '@' || c == '/' || c == ' ') c = '_';
    (void)save_png(out_dir() / (file + ".png"), img);
}

std::string device_description() {
    auto& g = test::gpu();
    if (!g.ctx) return "none";
    std::string d = g.ctx->device().capabilities().driver_name;
    if (const char* desc = std::getenv("GAMUT_GPU_DESCRIPTION")) d += std::string(" / ") + desc;
    return d;
}

} // namespace gamut::artifact
