// SPDX-License-Identifier: Apache-2.0
// Rendering-artifact harness (docs/RENDERING_ARTIFACTS.md): renders a small procedural scene
// through SceneRenderer at one quality preset and render scale, renders the same frame as a
// supersampled reference (4x4 ordered grid, box-filtered in linear light, no temporal filter, no
// FXAA, no MSAA), times every frame and records metrics into one JSON file
// (<build>/test_output/artifacts/artifacts.json, schema gamut.artifacts.v1) that
// tools/render/artifact_report.py compares between runs.
#pragma once

#include "artifact_metrics.hpp"
#include "gamut/render/scene_renderer.hpp"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace gamut::artifact {

struct Config {
    render::QualityTier tier{render::QualityTier::High};
    float scale{1.0f}; // render scale (1 = native, 0.5 = half resolution per axis)
    [[nodiscard]] std::string name() const;
};

// By default High native and Low half only (the fastest pair that still covers TAA and TAAU, for
// CI). GAMUT_ARTIFACT_CONFIGS=full: Low, Medium, High and Ultra at native and half render scale.
std::vector<Config> configs();

struct View {
    render::Camera3D camera;
    render::Environment env;
    render::DirectionalLight sun;
};

// Submits a frame's draws. `frame` counts from 0 within a sequence.
using SubmitFn = std::function<void(render::SceneRenderer&, int frame)>;
using ViewFn = std::function<View(int frame)>;

struct FramePerf {
    double wall_ms{0}; // CPU wall time of render + submit_and_wait (includes CPU work and driver)
    double gpu_ms{-1}; // sum of GPU pass timestamps (ADR-0500), -1 when timestamps are unavailable
};

class Rig {
public:
    // `tweak` adjusts the preset (e.g. turn SSAO off) for both the test and the reference. `options`
    // create the renderer under test (the reference keeps the defaults); GAMUT_ARTIFACT_REVERSED_Z=1
    // turns on reversed depth (ADR-1652) for every case, to compare a whole run against a baseline.
    Rig(Config config, std::uint32_t width, std::uint32_t height,
        std::function<void(render::RenderSettings&)> tweak = {}, render::SceneRendererOptions options = {});
    ~Rig();
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    // Renders frames [0, count) and returns the output of every frame from `keep_from` on.
    std::vector<Frame> run(int count, const ViewFn& view, const SubmitFn& submit, int keep_from = 0);
    // One output frame at `frame` with whatever history the renderer has.
    Frame step(const View& view, const SubmitFn& submit, int frame);
    // The supersampled reference of one frame (stateless).
    Frame reference(const View& view, const SubmitFn& submit, int frame);
    render::SceneRenderer& renderer() { return *sr_; }
    [[nodiscard]] const render::SceneRenderer& renderer() const { return *sr_; }
    [[nodiscard]] const render::RenderSettings& settings() const noexcept { return settings_; }
    [[nodiscard]] const std::vector<FramePerf>& perf() const noexcept { return perf_; }
    [[nodiscard]] std::uint32_t width() const noexcept { return w_; }
    [[nodiscard]] std::uint32_t height() const noexcept { return h_; }
    // Renderer + device bookkeeping for the record: path flags and GPU memory.
    std::map<std::string, double> path_stats() const;
    void save(const std::string& name, const Frame& f) const;

private:
    Config config_;
    std::uint32_t w_, h_;
    render::RenderSettings settings_, ref_settings_;
    std::unique_ptr<render::SceneRenderer> sr_, ref_;
    std::vector<FramePerf> perf_;
    bool timing_{false};
};

// One row of the results file.
struct Record {
    std::string scene, variant;
    Config config;
    std::map<std::string, double> metrics;
};
void record(const Record& r);
// Saves an 8-bit grey image of display luma into test_output/artifacts/<name>.png.
void save_frame(const std::string& name, const Frame& f);
// Saves frames side by side (before/after strips for the docs).
void save_strip(const std::string& name, const std::vector<const Frame*>& frames);

std::string device_description();

} // namespace gamut::artifact
