// SPDX-License-Identifier: Apache-2.0
// Rendering-artifact regression suite (docs/RENDERING_ARTIFACTS.md). Small procedural scenes, one
// per artifact family, rendered at Low/Medium/High/Ultra and at native and half render scale, and
// measured against a 16-sample supersampled reference: thin-feature coverage and shimmer, edge
// error, ghost residue behind tracked, untracked, alpha-tested, blended, particle and mirrored
// motion, camera-cut and projection-switch history, disocclusion, fine-texture detail, specular and
// shadow stability, water reflections and dynamic-resolution changes. Every case records its
// numbers in test_output/artifacts/artifacts.json (gamut.artifacts.v1); the CHECKs hold the
// confirmed fixes and a few hard ceilings, the rest is tracked by tools/render/artifact_report.py.
#include "artifact/artifact_harness.hpp"
#include "gpu_fixture.hpp"

#include <array>
#include <algorithm>
#include <string>
#include <cmath>
#include <cstdlib>
#include <map>
#include <utility>
#include <deque>

using namespace gamut;
using namespace gamut::render;
using namespace gamut::artifact;
using gamut::test::gpu;

namespace {

constexpr std::uint32_t W = 128, H = 128;
// Metres per output pixel on the z = 0 plane for the default camera (z = 6, 60 degree fov).
const float kPx = 2.0f * 6.0f * std::tan(math::radians(30.0f)) / static_cast<float>(H);

Environment black_env() {
    Environment env;
    env.draw_sky = false;
    env.clear_color = {0, 0, 0, 1};
    env.tonemap = false;
    env.auto_exposure = false;
    env.vignette = 0.0f;
    return env;
}

DirectionalLight no_sun() {
    DirectionalLight s;
    s.intensity = 0.0f;
    s.shadows = false;
    return s;
}

View front_view(float x = 0.0f, float y = 0.0f) {
    return {Camera3D::look_at({x, y, 6}, {x, y, 0}, {0, 1, 0}), black_env(), no_sun()};
}

void plain_settings(RenderSettings& s) {
    s.ssao = false;
    s.bloom = false;
    s.auto_exposure = false;
    s.contact_shadows = false;
}

struct Assets {
    GpuMesh cube, sphere, plane;
    rhi::TextureHandle checker, fine_checker, cutout;
    Assets() {
        auto& ctx = *gpu().ctx;
        cube = ctx.create_mesh(make_cube({0.5f, 0.5f, 0.5f}), "artifact_cube").value();
        sphere = ctx.create_mesh(make_uv_sphere(0.5f, 24, 12), "artifact_sphere").value();
        plane = ctx.create_mesh(make_plane({40, 40}, 1, 1.0f), "artifact_plane").value();
        checker = texture(16, 4, 60, 200, 255, "artifact_checker");      // 4-texel cells, dark/light grey
        fine_checker = texture(16, 1, 20, 235, 255, "artifact_fine");     // 1-texel cells, near black/white
        cutout = texture(16, 2, 255, 255, 0, "artifact_cutout");          // white, alpha stripes 2 texels wide
    }
    ~Assets() {
        auto& ctx = *gpu().ctx;
        ctx.destroy(cube);
        ctx.destroy(sphere);
        ctx.destroy(plane);
        for (auto t : {checker, fine_checker, cutout}) ctx.device().destroy(t);
    }
    Assets(const Assets&) = delete;
    Assets& operator=(const Assets&) = delete;

    // a/b: grey levels of the two cells; alpha_b: alpha of the second cell (0: cut out).
    static rhi::TextureHandle texture(std::uint32_t size, std::uint32_t cell, std::uint8_t a, std::uint8_t b, std::uint8_t alpha_b,
                                      const char* name) {
        Image img;
        img.width = img.height = size;
        img.pixels.resize(std::size_t{size} * size * 4);
        for (std::uint32_t y = 0; y < size; ++y)
            for (std::uint32_t x = 0; x < size; ++x) {
                const bool odd = ((x / cell) + (y / cell)) % 2 == 1;
                // The cut-out is vertical stripes (a leaf or chain-link pattern), not a checker.
                const bool second = alpha_b == 0 ? (x / cell) % 2 == 1 : odd;
                std::uint8_t* p = &img.pixels[(std::size_t{y} * size + x) * 4];
                p[0] = p[1] = p[2] = second ? b : a;
                p[3] = second ? alpha_b : 255;
            }
        TextureOptions o;
        o.name = name;
        return gpu().ctx->create_texture(img, o).value();
    }
};

Material unlit(float v = 1.0f) {
    Material m;
    m.unlit = true;
    m.base_color = {v, v, v, 1};
    return m;
}

Material textured(rhi::TextureHandle t, math::Vec2 repeats) {
    Material m = unlit();
    m.base_color_texture = t;
    m.uv_scale = repeats;
    return m;
}

math::Mat4 box(math::Vec3 centre, math::Vec3 size, float roll = 0.0f) {
    return math::Mat4::trs(centre, math::Quat::axis_angle({0, 0, 1}, roll), size);
}

// A fence of vertical bars 0.35-1.5 px wide, horizontal wires 0.4-0.8 px thick tilted by two
// degrees (so their stair steps crawl), and a 1 px railing at 30 degrees.
void submit_fence(SceneRenderer& sr, const Assets& a, float grey = 1.0f) {
    const Material white = unlit(grey);
    const std::array<float, 4> widths{0.35f, 0.6f, 1.0f, 1.5f};
    int i = 0;
    for (float x = -3.0f; x <= 3.0f; x += 0.37f, ++i)
        sr.submit(a.cube, white, box({x, 1.6f, 0}, {widths[static_cast<std::size_t>(i) % 4] * kPx, 2.6f, 0.02f}));
    const std::array<float, 3> thick{0.4f, 0.6f, 0.8f};
    i = 0;
    for (float y = -0.4f; y >= -2.6f; y -= 0.45f, ++i)
        sr.submit(a.cube, white, box({0, y, 0}, {6.4f, thick[static_cast<std::size_t>(i) % 3] * kPx, 0.02f}, math::radians(2.0f)));
    sr.submit(a.cube, white, box({0.5f, -1.5f, 0.1f}, {7.0f, 1.0f * kPx, 0.02f}, math::radians(30.0f)));
}

void submit_backdrop(SceneRenderer& sr, const Assets& a, rhi::TextureHandle tex = {}, float z = -1.0f) {
    sr.submit(a.cube, textured(tex ? tex : a.checker, {24, 24}), box({0, 0, z}, {12, 12, 0.02f}));
}

struct Sequence {
    std::vector<Frame> out, ref;
};

// Renders `frames` frames and, from `measure_from` on, their references.
Sequence run_with_reference(Rig& rig, int frames, int measure_from, const ViewFn& view, const SubmitFn& submit) {
    Sequence s;
    for (int f = 0; f < frames; ++f) {
        Frame o = rig.step(view(f), submit, f);
        if (f >= measure_from) {
            s.out.push_back(std::move(o));
            s.ref.push_back(rig.reference(view(f), submit, f));
        }
    }
    return s;
}

std::map<std::string, double> base_metrics(const Rig& rig) { return rig.path_stats(); }

// No temporal or multisample anti-aliasing on this path (FXAA at most): Medium at native scale.
bool fxaa_only(const Rig& rig) {
    auto p = rig.path_stats();
    return p["path.taa"] <= 0.0 && p["path.msaa_samples"] <= 1.0;
}

// --- Moving content: ghost residue behind it --------------------------------------------------
// The dynamic part of every frame is where its reference differs from the reference of the static
// part alone. The trail is what the dynamic part covered in the previous four frames and no longer
// covers; the output there should look like the background, and everything it shows extra is ghost.
struct TrailResult {
    double ghost_mae{0}, ghost_max{0}, ghost_energy{0}, object_mae{0}, static_mae{0};
};

TrailResult trail_test(Rig& rig, int frames, const ViewFn& view, const SubmitFn& static_part, const SubmitFn& dynamic_part,
                       const std::string& save_name = {}) {
    const auto all = [&](SceneRenderer& sr, int f) {
        static_part(sr, f);
        dynamic_part(sr, f);
    };
    std::deque<Mask> history;
    TrailResult r;
    int n = 0;
    Frame bg;
    bool have_bg = false;
    Mask touched;
    Frame last_out, last_ref;
    for (int f = 0; f < frames; ++f) {
        Frame out = rig.step(view(f), all, f);
        if (!have_bg || f == 0) {
            bg = rig.reference(view(f), static_part, f);
            have_bg = true;
            touched.assign(bg.size(), 0);
        }
        Frame ref = rig.reference(view(f), all, f);
        Mask dyn(ref.size(), 0);
        for (std::size_t i = 0; i < ref.size(); ++i) dyn[i] = std::abs(ref.display[i] - bg.display[i]) > 4.0f;
        // Dilate the current coverage by two pixels: anti-aliased silhouettes are not trail.
        Mask cur = dyn;
        for (int pass = 0; pass < 2; ++pass) {
            Mask d = cur;
            for (std::uint32_t y = 0; y < ref.h; ++y)
                for (std::uint32_t x = 0; x < ref.w; ++x) {
                    const std::size_t i = std::size_t{y} * ref.w + x;
                    if (cur[i]) continue;
                    if ((x > 0 && cur[i - 1]) || (x + 1 < ref.w && cur[i + 1]) || (y > 0 && cur[i - ref.w]) ||
                        (y + 1 < ref.h && cur[i + ref.w]))
                        d[i] = 1;
                }
            cur = std::move(d);
        }
        for (std::size_t i = 0; i < dyn.size(); ++i) touched[i] |= cur[i];
        if (f >= 8) {
            Mask trail(ref.size(), 0);
            for (const Mask& h : history)
                for (std::size_t i = 0; i < h.size(); ++i) trail[i] |= h[i];
            for (std::size_t i = 0; i < trail.size(); ++i) trail[i] = trail[i] && !cur[i];
            const double obj_energy = std::max(1.0, energy(ref, dyn) - energy(bg, dyn));
            if (count(trail) > 0) {
                r.ghost_mae += mae(out, ref, trail);
                r.ghost_max = std::max(r.ghost_max, max_abs(out, ref, trail));
                r.ghost_energy += ghost_residue(out, ref, trail, obj_energy);
            }
            r.object_mae += mae(out, ref, dyn);
            Mask still(ref.size(), 0);
            for (std::size_t i = 0; i < still.size(); ++i) still[i] = !touched[i];
            r.static_mae += mae(out, ref, still);
            ++n;
        }
        history.push_back(dyn);
        if (history.size() > 4) history.pop_front();
        if (f == frames - 1) {
            last_out = std::move(out);
            last_ref = std::move(ref);
        }
    }
    if (n) {
        r.ghost_mae /= n;
        r.ghost_energy /= n;
        r.object_mae /= n;
        r.static_mae /= n;
    }
    if (!save_name.empty()) save_strip(save_name, {&last_out, &last_ref});
    return r;
}

void record_trail(const std::string& scene, const std::string& variant, const Config& c, const Rig& rig, const TrailResult& t) {
    auto m = base_metrics(rig);
    m["ghost_mae"] = t.ghost_mae;
    m["ghost_max"] = t.ghost_max;
    m["ghost_energy"] = t.ghost_energy;
    m["object_mae"] = t.object_mae;
    m["static_mae"] = t.static_mae;
    record({scene, variant, c, m});
}

} // namespace

// --- Thin features: fences, wires, railings ---------------------------------------------------
TEST_CASE("gpu artifacts: thin fence coverage, shimmer and stair-stepping") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    for (const Config& c : configs()) {
        Rig rig(c, W, H, plain_settings);
        const SubmitFn fence = [&](SceneRenderer& sr, int) { submit_fence(sr, a); };
        // Static camera: only the jitter moves. 40 frames converge any history; the last 24 measure it.
        const auto frames = rig.run(40, [](int) { return front_view(); }, fence, 16);
        const Frame ref = rig.reference(front_view(), fence, 0);
        const Mask edges = edge_mask(ref);
        const Flicker fl = flicker(frames, edges);
        const Frame& last = frames.back();
        auto m = base_metrics(rig);
        m["flicker_mean"] = fl.mean;
        m["flicker_p99"] = fl.p99;
        m["flicker_step"] = fl.mean_step;
        m["edge_mae"] = mae(last, ref, edges);
        m["psnr"] = psnr(last, ref);
        m["ssim"] = ssim(last, ref);
        const Mask all = full_mask(ref);
        m["coverage_ratio"] = energy(last, all) / std::max(energy(ref, all), 1e-6);
        // Coverage of the sub-pixel bars alone (upper half): what thins out or breaks into dashes.
        const Mask bars = rect_mask(ref, 0, 4, static_cast<int>(W), static_cast<int>(H) / 2 - 8);
        m["bar_coverage_ratio"] = energy(last, bars) / std::max(energy(ref, bars), 1e-6);
        rig.save("fence_static", last);
        save_strip(c.name() + "_fence_vs_reference", {&last, &ref});

        // Slow pan, a third of a pixel per frame: crawling stair steps and shimmer under motion.
        Rig pan(c, W, H, plain_settings);
        const auto view = [](int f) { return front_view(static_cast<float>(f) * kPx / 3.0f); };
        const Sequence s = run_with_reference(pan, 40, 16, view, fence);
        std::vector<Mask> masks;
        double pan_mae = 0;
        for (std::size_t i = 0; i < s.ref.size(); ++i) {
            masks.push_back(edge_mask(s.ref[i]));
            pan_mae += mae(s.out[i], s.ref[i], masks.back());
        }
        const Flicker ef = error_flicker(s.out, s.ref, masks);
        m["pan_edge_mae"] = pan_mae / static_cast<double>(s.ref.size());
        m["pan_error_step"] = ef.mean_step;
        m["pan_error_step_p99"] = ef.p99;
        record({"thin_fence", "perspective", c, m});
        CHECK(std::isfinite(m["edge_mae"]));
        // Hard ceiling: the fence must stay a fence (no tier may lose more than half its light). The
        // one exception is Medium at native scale (FXAA only, no MSAA or TAA): a documented open
        // item (docs/RENDERING_ARTIFACTS.md D6), gated at its measured level so it cannot get worse.
        CHECK(m["coverage_ratio"] > (fxaa_only(rig) ? 0.38 : 0.5));
        // ADR-1296: with temporal upscaling, the same still fence before the spatial sample weight.
        if (rig.path_stats()["path.temporal_upscale"] > 0.0) {
            Rig legacy(c, W, H, [](RenderSettings& st) {
                plain_settings(st);
                st.taa_upscale_spatial_weight = false;
            });
            const auto lf = legacy.run(40, [](int) { return front_view(); }, fence, 16);
            auto lm = base_metrics(legacy);
            const Flicker lfl = flicker(lf, edges);
            lm["flicker_mean"] = lfl.mean;
            lm["flicker_p99"] = lfl.p99;
            lm["edge_mae"] = mae(lf.back(), ref, edges);
            lm["psnr"] = psnr(lf.back(), ref);
            lm["coverage_ratio"] = energy(lf.back(), all) / std::max(energy(ref, all), 1e-6);
            record({"thin_fence", "perspective_spatial_legacy", c, lm});
            CHECK(m["edge_mae"] < lm["edge_mae"]);
        }
    }
}

TEST_CASE("gpu artifacts: orthographic thin fence") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    for (const Config& c : configs()) {
        Rig rig(c, W, H, plain_settings);
        const auto view = [](int f) {
            View v = front_view(static_cast<float>(f) * kPx / 3.0f);
            v.camera.ortho_height = 2.0f * 6.0f * std::tan(math::radians(30.0f)); // same pixel size at z = 0
            return v;
        };
        const SubmitFn fence = [&](SceneRenderer& sr, int) { submit_fence(sr, a); };
        const auto still = rig.run(40, [&](int) { return view(0); }, fence, 16);
        const Frame ref = rig.reference(view(0), fence, 0);
        const Mask edges = edge_mask(ref);
        const Flicker fl = flicker(still, edges);
        auto m = base_metrics(rig);
        m["flicker_mean"] = fl.mean;
        m["flicker_p99"] = fl.p99;
        m["edge_mae"] = mae(still.back(), ref, edges);
        m["coverage_ratio"] = energy(still.back(), full_mask(ref)) / std::max(energy(ref, full_mask(ref)), 1e-6);
        Rig pan(c, W, H, plain_settings);
        const Sequence s = run_with_reference(pan, 40, 16, view, fence);
        std::vector<Mask> masks;
        for (const Frame& r : s.ref) masks.push_back(edge_mask(r));
        const Flicker ef = error_flicker(s.out, s.ref, masks);
        m["pan_error_step"] = ef.mean_step;
        rig.save("fence_ortho", still.back());
        record({"thin_fence", "orthographic", c, m});
        CHECK(m["coverage_ratio"] > (fxaa_only(rig) ? 0.40 : 0.5)); // D6, as above
    }
}

// --- Moving objects: tracked, untracked and alpha-tested --------------------------------------
TEST_CASE("gpu artifacts: ghosting behind moving objects") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    struct Variant {
        const char* name;
        std::uint64_t motion_id;
        bool cutout;
        bool legacy;
        bool ring_legacy = false; // before ADR-1291: the dilated ring keeps its history
    };
    for (const Config& c : configs()) {
        std::map<std::string, TrailResult> got;
        bool temporal = false;
        for (const Variant v : {Variant{"tracked", 7, false, false}, Variant{"tracked_ring_legacy", 7, false, false, true},
                                Variant{"untracked", 0, false, false},
                                Variant{"alpha_tested_legacy", 7, true, true}, Variant{"alpha_tested", 7, true, false}}) {
            Rig rig(c, W, H, [&](RenderSettings& s) {
                plain_settings(s);
                s.alpha_tested_motion = !v.legacy; // legacy: before docs/RENDERING_ARTIFACTS.md D2
                if (v.ring_legacy) s.taa_ring_rejection_px = 0.0f;
            });
            const SubmitFn bg = [&](SceneRenderer& sr, int) { submit_backdrop(sr, a); };
            const SubmitFn obj = [&, v](SceneRenderer& sr, int f) {
                Material m = unlit();
                if (v.cutout) {
                    m.base_color_texture = a.cutout;
                    m.alpha_cutoff = 0.5f;
                    m.uv_scale = {2, 2};
                }
                const float x = -2.6f + 0.3f * static_cast<float>(f); // ~5.5 px per frame
                sr.submit(a.cube, m, box({x, 0, 0.5f}, {0.9f, 1.6f, 0.05f}), v.motion_id);
            };
            const TrailResult t = trail_test(rig, 20, [](int) { return front_view(); }, bg, obj, c.name() + "_moving_" + v.name);
            record_trail("moving_object", v.name, c, rig, t);
            got[v.name] = t;
            temporal = rig.path_stats()["path.taa"] > 0.0;
        }
        // Regression gates relative to the same run (device-independent): motion vectors reconstruct
        // the object, and D2 keeps doing so for alpha-tested draws.
        // Only where history is used: without TAA motion vectors change nothing.
        if (temporal) {
            CHECK(got["tracked"].object_mae < 0.5 * got["untracked"].object_mae);
            CHECK(got["alpha_tested"].object_mae < 0.8 * got["alpha_tested_legacy"].object_mae);
            // ADR-1291 (docs/RENDERING_ARTIFACTS.md D7): dropping the ring's foreign history shortens
            // the stripe trail behind the object (lavapipe: High@1 23.4 -> 18.4, TAAU Low@0.5 only
            // 38.3 -> 37.0, whose remaining trail is a separate limitation).
            CHECK(got["tracked"].ghost_mae < got["tracked_ring_legacy"].ghost_mae);
        }
    }
}

// --- Stale thin-feature locks (D3) -------------------------------------------------------------
// Dark wires in front of a bright panel that disappears (an untracked object leaving, a light going
// out): the locked wire pixels hold a history of wire + panel. Without the lock shading check that
// bright history survives unclipped for the lock's lifetime; the metric is the excess error on the
// fence's pixels in the frames after the change, against the converged error.
TEST_CASE("gpu artifacts: thin-feature locks after a background change") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    for (const Config& c : configs()) {
        std::map<std::string, double> before, after_fix;
        for (const bool legacy : {true, false}) {
            Rig rig(c, W, H, [&](RenderSettings& s) {
                plain_settings(s);
                if (legacy) s.taa_lock_luma_ratio = 0.0f; // before docs/RENDERING_ARTIFACTS.md D3
                else if (const char* r = std::getenv("GAMUT_ARTIFACT_LOCK_RATIO")) s.taa_lock_luma_ratio = std::strtof(r, nullptr); // tuning sweeps
            });
            const SubmitFn with_panel = [&](SceneRenderer& sr, int) {
                submit_fence(sr, a, 0.15f);
                sr.submit(a.cube, unlit(0.9f), box({0, 0, -0.6f}, {7.0f, 6.0f, 0.05f}));
            };
            const SubmitFn without = [&](SceneRenderer& sr, int) { submit_fence(sr, a, 0.15f); };
            (void)rig.run(32, [](int) { return front_view(); }, with_panel);
            std::vector<Frame> after;
            for (int f = 0; f < 16; ++f) after.push_back(rig.step(front_view(), without, 32 + f));
            const Frame ref = rig.reference(front_view(), without, 32);
            // The fence's own pixels (and one around them): where a lock can hold the panel.
            const Frame fence_white = rig.reference(front_view(), [&](SceneRenderer& sr, int) { submit_fence(sr, a); }, 32);
            Mask fence(ref.size(), 0);
            for (std::size_t i = 0; i < ref.size(); ++i) fence[i] = fence_white.display[i] > 4.0f;
            const double converged = mae(after.back(), ref, fence);
            auto m = base_metrics(rig);
            m["lock_excess_f1"] = mae(after[1], ref, fence) - converged;
            m["lock_excess_f3"] = mae(after[3], ref, fence) - converged;
            m["lock_excess_f6"] = mae(after[6], ref, fence) - converged;
            m["lock_ghost_max_f3"] = max_abs(after[3], ref, fence);
            m["converged_mae"] = converged;
            save_strip(c.name() + "_lock_" + (legacy ? "legacy" : "checked"), {&after[1], &after[3], &after[6], &ref});
            record({"thin_lock", legacy ? "background_change_legacy" : "background_change", c, m});
            (legacy ? before : after_fix) = m;
        }
        // D3 gate: less stale-lock residue than the unchecked locks, and no worse once converged.
        if (before["path.taa"] > 0.0) { // locks exist only in the TAA resolve
            CHECK(after_fix["lock_excess_f3"] < 0.85 * before["lock_excess_f3"]);
            CHECK(after_fix["converged_mae"] < 1.05 * before["converged_mae"]);
        }
    }
}

// --- Camera cuts and projection switches --------------------------------------------------------
TEST_CASE("gpu artifacts: history after camera cuts") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    const SubmitFn scene = [&](SceneRenderer& sr, int) {
        submit_backdrop(sr, a, a.fine_checker, -1.5f);
        submit_fence(sr, a);
        sr.submit(a.cube, unlit(0.9f), box({-1.5f, 0.3f, 0.6f}, {1.0f, 1.0f, 1.0f}), 11);
    };
    const View shot_a = front_view();
    View shot_b = front_view();
    shot_b.camera = Camera3D::look_at({3.0f, 1.2f, 4.0f}, {-0.8f, 0.0f, -0.5f}, {0, 1, 0});
    View shot_ortho = front_view();
    shot_ortho.camera.ortho_height = 5.0f;
    // How the renderer learns about the cut: not at all (automatic detection only), through
    // set_camera_source() (what the runtime does when the primary camera entity changes), or an
    // explicit reset_history() (the control). `legacy` turns automatic detection off: the
    // behaviour before docs/RENDERING_ARTIFACTS.md D1, kept measurable for before/after.
    enum class Tell { Nothing, Source, Reset };
    struct Variant {
        const char* name;
        const View* after;
        Tell tell;
        bool legacy;
    };
    for (const Config& c : configs()) {
        // The explicit resets run first: they are the controls. A history-less first frame aliases,
        // so the leak of the previous shot is measured against the control's frames, not the reference.
        std::map<const View*, std::vector<Frame>> control;
        for (const Variant v : {Variant{"cut_with_reset", &shot_b, Tell::Reset, false},
                                Variant{"projection_switch_with_reset", &shot_ortho, Tell::Reset, false},
                                Variant{"cut_legacy", &shot_b, Tell::Nothing, true}, Variant{"cut", &shot_b, Tell::Nothing, false},
                                Variant{"cut_camera_source", &shot_b, Tell::Source, false},
                                Variant{"projection_switch_legacy", &shot_ortho, Tell::Nothing, true},
                                Variant{"projection_switch", &shot_ortho, Tell::Nothing, false}}) {
            Rig rig(c, W, H, [&](RenderSettings& s) {
                plain_settings(s);
                s.taa_cut_detection = !v.legacy;
            });
            if (v.tell == Tell::Source) rig.renderer().set_camera_source(1);
            (void)rig.run(24, [&](int) { return shot_a; }, scene);
            if (v.tell == Tell::Reset) rig.renderer().reset_history();
            if (v.tell == Tell::Source) rig.renderer().set_camera_source(2);
            std::vector<Frame> after;
            for (int f = 0; f < 24; ++f) {
                after.push_back(rig.step(*v.after, scene, 24 + f));
                if (f == 0 && !v.legacy && v.tell == Tell::Source) CHECK(rig.renderer().stats().camera_cut);
            }
            const Frame ref = rig.reference(*v.after, scene, 24);
            const Mask all = full_mask(ref);
            const double converged = mae(after.back(), ref, all);
            auto m = base_metrics(rig);
            m["cut_mae_f0"] = mae(after[0], ref, all);
            m["cut_mae_f1"] = mae(after[1], ref, all);
            m["cut_mae_f3"] = mae(after[3], ref, all);
            m["converged_mae"] = converged;
            m["cut_excess_f0"] = m["cut_mae_f0"] - converged;
            m["cut_excess_f1"] = m["cut_mae_f1"] - converged;
            // The previous shot showing through: its own reference, compared where the shots differ.
            const Frame ref_a = rig.reference(shot_a, scene, 0);
            Mask differs(ref.size(), 0);
            for (std::size_t i = 0; i < ref.size(); ++i) differs[i] = std::abs(ref_a.display[i] - ref.display[i]) > 16.0f;
            m["cut_ghost_max_f0"] = max_abs(after[0], ref, differs);
            m["cut_ghost_max_f1"] = max_abs(after[1], ref, differs);
            // Previous-shot pixels: closer to the old shot's reference than to the new one's by a
            // clear margin. Aliasing in a history-less first frame does not look like shot A, so
            // this counts only ghosting (the max above also counts aliasing).
            const auto prev_shot = [&](const Frame& out) {
                std::size_t n = 0, k = 0;
                for (std::size_t i = 0; i < ref.size(); ++i) {
                    if (!differs[i]) continue;
                    ++n;
                    if (std::abs(out.display[i] - ref_a.display[i]) + 16.0f < std::abs(out.display[i] - ref.display[i])) ++k;
                }
                return n ? static_cast<double>(k) / static_cast<double>(n) : 0.0;
            };
            m["prev_shot_f0"] = prev_shot(after[0]);
            m["prev_shot_f1"] = prev_shot(after[1]);
            m["prev_shot_f3"] = prev_shot(after[3]);
            // History leak: how far this run is from a clean reset where the shots differ (0 for an exact reset).
            if (v.tell == Tell::Reset) control[v.after] = after;
            const std::vector<Frame>& clean = control.at(v.after);
            m["leak_f0"] = mae(after[0], clean[0], differs);
            m["leak_f1"] = mae(after[1], clean[1], differs);
            m["leak_f3"] = mae(after[3], clean[3], differs);
            save_strip(c.name() + "_camera_" + v.name, {&after[0], &after[1], &after.back(), &ref});
            record({"camera_cut", v.name, c, m});
            if (v.tell != Tell::Nothing) {
                // An explicit reset or a camera-source change leaves no trace of the previous shot.
                CHECK(m["leak_f0"] < 0.5);
                CHECK(m["leak_f1"] < 0.5);
            }
        }
    }
}

// --- Zoom -----------------------------------------------------------------------------------------
// A scope or aim-down-sights snap (60 to 20 degrees in one frame) and a smooth zoom over the same
// range: how far from the supersampled reference the frames after the change are, and how much
// the zoomed, still image then shimmers. The snap is past the cut detector's 1.5x field-of-view
// threshold, so the default path starts history afresh; `snap_keep_history` turns detection off.
TEST_CASE("gpu artifacts: zoom snaps and smooth zooms") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    const SubmitFn scene = [&](SceneRenderer& sr, int) {
        submit_backdrop(sr, a, a.fine_checker, -1.5f);
        submit_fence(sr, a);
    };
    const auto at_fov = [](float degrees) {
        View v = front_view();
        v.camera.fov_y = math::radians(degrees);
        return v;
    };
    for (const Config& c : configs()) {
        // ADR-1654: the default keeps the history with the weight ramp; `snap_cut` is the cut it
        // replaced and `snap_keep_history` keeps it without the ramp (cut detection off).
        std::map<std::string, double> cut_f0;
        bool taa = false;
        for (const int mode : {0, 1, 2}) {
            Rig rig(c, W, H, [&](RenderSettings& s) {
                plain_settings(s);
                s.taa_cut_detection = mode != 2;
                s.taa_zoom_history = mode == 0;
            });
            (void)rig.run(24, [&](int) { return at_fov(60.0f); }, scene);
            taa = rig.path_stats()["path.taa"] > 0.0;
            std::vector<Frame> after;
            for (int f = 0; f < 24; ++f) {
                after.push_back(rig.step(at_fov(20.0f), scene, 24 + f));
                if (f == 0 && taa) CHECK(rig.renderer().stats().camera_cut == (mode == 1));
            }
            const Frame ref = rig.reference(at_fov(20.0f), scene, 24);
            const Mask all = full_mask(ref);
            auto m = base_metrics(rig);
            for (const int f : {0, 1, 3, 7}) m["zoom_mae_f" + std::to_string(f)] = mae(after[static_cast<std::size_t>(f)], ref, all);
            m["converged_mae"] = mae(after.back(), ref, all);
            const std::vector<Frame> settled(after.begin() + 8, after.end());
            const Flicker fl = flicker(settled, all);
            m["zoomed_flicker_mean"] = fl.mean;
            m["zoomed_flicker_p99"] = fl.p99;
            const char* name = mode == 0 ? "snap" : mode == 1 ? "snap_cut" : "snap_keep_history";
            save_strip(c.name() + "_zoom_" + name, {&after[0], &after[1], &after[7], &ref});
            cut_f0[name] = m["zoom_mae_f0"];
            record({"zoom", name, c, m});
        }
        if (taa) CHECK(cut_f0["snap"] <= cut_f0["snap_cut"]);
        // Smooth zoom: 60 to 20 degrees over 16 frames (geometric steps of 7%), then held.
        Rig rig(c, W, H, plain_settings);
        const auto view = [&](int f) {
            const float t = std::clamp(static_cast<float>(f - 16) / 16.0f, 0.0f, 1.0f);
            return at_fov(60.0f * std::pow(20.0f / 60.0f, t));
        };
        const Sequence s = run_with_reference(rig, 40, 16, view, scene);
        auto m = base_metrics(rig);
        const std::vector<Frame> zoom_out(s.out.begin(), s.out.begin() + 16), zoom_ref(s.ref.begin(), s.ref.begin() + 16);
        std::vector<Mask> masks(zoom_ref.size(), full_mask(s.ref.front()));
        const Flicker ef = error_flicker(zoom_out, zoom_ref, masks);
        m["zoom_mae"] = ef.mean;
        m["zoom_error_step"] = ef.mean_step;
        m["held_mae_f0"] = mae(s.out[16], s.ref[16], masks[0]);
        m["held_mae_f7"] = mae(s.out[23], s.ref[23], masks[0]);
        save_strip(c.name() + "_zoom_smooth", {&s.out[8], &s.out[16], &s.ref[16]});
        record({"zoom", "smooth", c, m});
        CHECK(m["zoom_mae"] < 60.0);
    }
}

// --- Disocclusion --------------------------------------------------------------------------------
TEST_CASE("gpu artifacts: disocclusion behind a moving occluder") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    for (const Config& c : configs()) {
        bool perspective_active = false;
        for (const bool ortho : {false, true}) {
            Rig rig(c, W, H, plain_settings);
            const auto view = [ortho](int) {
                View v = front_view();
                if (ortho) v.camera.ortho_height = 2.0f * 6.0f * std::tan(math::radians(30.0f));
                return v;
            };
            const SubmitFn bg = [&](SceneRenderer& sr, int) { submit_backdrop(sr, a, a.fine_checker, -1.0f); };
            const SubmitFn occluder = [&](SceneRenderer& sr, int f) {
                const float x = -2.0f + 0.16f * static_cast<float>(f); // 3 px per frame
                sr.submit(a.cube, unlit(0.0f), box({x, 0, 1.0f}, {1.2f, 4.0f, 0.1f}), 21);
            };
            const TrailResult t = trail_test(rig, 24, view, bg, occluder, c.name() + (ortho ? "_disocclusion_ortho" : "_disocclusion"));
            auto m = base_metrics(rig);
            m["revealed_mae"] = t.ghost_mae;
            m["revealed_max"] = t.ghost_max;
            m["occluder_mae"] = t.object_mae;
            m["static_mae"] = t.static_mae;
            record({"disocclusion", ortho ? "orthographic" : "perspective", c, m});
            // D4 gate: wherever the device runs the perspective disocclusion test, orthographic does too.
            const bool active = rig.renderer().stats().taa_disocclusion;
            if (!ortho) perspective_active = active;
            else if (perspective_active) CHECK(active);
        }
    }
}

// --- Depth precision: coplanar layers at distance ----------------------------------------------
// A road over terrain, a decal or a poster on a wall sits a centimetre in front of the surface
// behind it. Four such pairs (a bright layer 1 cm in front of a dark one) at 25, 100, 250 and 450 m,
// each filling a quarter of the screen. Every pixel of a pair should show the front layer;
// `fight_*` is the fraction that shows the back one (z-fighting).
namespace {
std::vector<std::pair<Config, bool>> depth_precision_cases() {
    std::vector<std::pair<Config, bool>> out;
    for (const Config& c : configs())
        for (const bool reversed : {false, true}) out.emplace_back(c, reversed);
    return out;
}
} // namespace

TEST_CASE("gpu artifacts: depth precision of coplanar layers at distance") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    const std::array<float, 4> dist{25.0f, 100.0f, 250.0f, 450.0f};
    constexpr float kSep = 0.01f;
    const auto view = [](int) {
        View v = front_view();
        v.camera = Camera3D::look_at({0, 0, 0}, {0, 0, -1}, {0, 1, 0});
        v.camera.z_near = 0.1f;
        v.camera.z_far = 500.0f;
        return v;
    };
    const SubmitFn pairs = [&](SceneRenderer& sr, int) {
        for (std::size_t i = 0; i < dist.size(); ++i) {
            const float d = dist[i];
            const float sx = (i % 2 == 0) ? -1.0f : 1.0f, sy = (i < 2) ? 1.0f : -1.0f;
            const float off = 0.5f * std::tan(math::radians(30.0f)) * d, size = 0.4f * d;
            sr.submit(a.cube, unlit(0.2f), box({sx * off, sy * off, -d}, {size, size, 1e-4f}));
            sr.submit(a.cube, unlit(1.0f), box({sx * off, sy * off, -d + kSep}, {size, size, 1e-4f}));
        }
    };
    // ADR-1652: each configuration with standard and with reversed depth.
    for (const auto& [c, reversed] : depth_precision_cases()) {
        SceneRendererOptions options;
        options.reversed_z = reversed;
        Rig rig(c, W, H, plain_settings, options);
        const bool active = rig.renderer().reversed_z();
        if (reversed && !active) continue; // GLES or no float depth: nothing new to measure
        const auto frames = rig.run(12, view, pairs, 4);
        auto m = base_metrics(rig);
        const char* names[] = {"fight_25m", "fight_100m", "fight_250m", "fight_450m"};
        for (std::size_t i = 0; i < dist.size(); ++i) {
            const int cx = static_cast<int>(W) / 4 + (i % 2 == 0 ? 0 : static_cast<int>(W) / 2);
            const int cy = static_cast<int>(H) / 4 + (i < 2 ? 0 : static_cast<int>(H) / 2);
            const Mask inner = rect_mask(frames.back(), cx - 14, cy - 14, cx + 14, cy + 14);
            double back = 0, n = 0;
            for (const Frame& f : frames)
                for (std::size_t p = 0; p < f.size(); ++p)
                    if (inner[p]) {
                        back += f.display[p] < 190.0f ? 1.0 : 0.0;
                        n += 1.0;
                    }
            m[names[i]] = back / std::max(n, 1.0);
        }
        save_strip(c.name() + (active ? "_depth_precision_reversed_z" : "_depth_precision"), {&frames.back()});
        record({"depth_precision", active ? "coplanar_1cm_reversed_z" : "coplanar_1cm", c, m});
        // D10 gate: reversed float depth resolves a 1 cm layer at every distance of the scene.
        if (active)
            for (const char* n : names) CHECK_MESSAGE(m[n] < 0.01, n, " ", m[n]);
    }
}

// --- Fine texture detail -------------------------------------------------------------------------
TEST_CASE("gpu artifacts: fine texture detail and shimmer at grazing angles") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    for (const Config& c : configs()) {
        Rig rig(c, W, H, plain_settings);
        const auto view = [](int f) {
            View v = front_view();
            const float z = 6.0f - 0.02f * static_cast<float>(f);
            v.camera = Camera3D::look_at({0, 1.2f, z}, {0, 0, z - 12.0f}, {0, 1, 0});
            return v;
        };
        const SubmitFn ground = [&](SceneRenderer& sr, int) {
            sr.submit(a.plane, textured(a.checker, {160, 160}), math::Mat4::translation({0, 0, 0}));
        };
        const auto still = rig.run(40, [&](int) { return view(0); }, ground, 16);
        const Frame ref = rig.reference(view(0), ground, 0);
        const Mask near = rect_mask(ref, 0, static_cast<int>(H) * 3 / 4, static_cast<int>(W), static_cast<int>(H));
        const Mask far = rect_mask(ref, 0, static_cast<int>(H) / 2 + 2, static_cast<int>(W), static_cast<int>(H) * 5 / 8);
        const Flicker fl = flicker(still, full_mask(ref));
        const Flicker fl_far = flicker(still, far);
        auto m = base_metrics(rig);
        m["flicker_mean"] = fl.mean;
        m["flicker_far_mean"] = fl_far.mean;
        m["flicker_far_p99"] = fl_far.p99;
        m["detail_ratio_near"] = laplacian(still.back(), near) / std::max(laplacian(ref, near), 1e-6);
        m["detail_ratio_far"] = laplacian(still.back(), far) / std::max(laplacian(ref, far), 1e-6);
        m["near_mae"] = mae(still.back(), ref, near);
        m["far_mae"] = mae(still.back(), ref, far);
        m["ssim"] = ssim(still.back(), ref);
        Rig dolly(c, W, H, plain_settings);
        const Sequence s = run_with_reference(dolly, 40, 16, view, ground);
        std::vector<Mask> masks(s.ref.size(), full_mask(ref));
        const Flicker ef = error_flicker(s.out, s.ref, masks);
        m["dolly_error_step"] = ef.mean_step;
        m["dolly_mae"] = ef.mean;
        save_strip(c.name() + "_fine_texture", {&still.back(), &ref});
        record({"fine_texture", "ground", c, m});
        // ADR-1298 (D9): the native resolve without the resample weight, in the same run. Under the
        // dolly the checker reprojects at fractional offsets every frame and settled towards grey.
        if (m["path.taa"] > 0.0 && m["path.temporal_upscale"] <= 0.0) {
            Rig legacy(c, W, H, [](RenderSettings& st) {
                plain_settings(st);
                st.taa_resample_weight = 0.0f;
            });
            const Sequence ls = run_with_reference(legacy, 40, 16, view, ground);
            const Flicker lf = error_flicker(ls.out, ls.ref, masks);
            auto lm = base_metrics(legacy);
            lm["dolly_error_step"] = lf.mean_step;
            lm["dolly_mae"] = lf.mean;
            record({"fine_texture", "ground_resample_legacy", c, lm});
            CHECK(m["dolly_mae"] < lf.mean);
        }
    }
}

// --- Specular highlights --------------------------------------------------------------------------
TEST_CASE("gpu artifacts: specular highlight stability") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    const auto lit = [](int f) {
        View v = front_view();
        const float ang = math::radians(0.25f * static_cast<float>(f));
        v.camera = Camera3D::look_at({6.0f * std::sin(ang), 0.5f, 6.0f * std::cos(ang)}, {0, 0, 0}, {0, 1, 0});
        v.sun.intensity = 3.0f;
        v.sun.shadows = false;
        v.sun.direction = {-0.3f, -0.5f, -1.0f};
        return v;
    };
    const SubmitFn spheres = [&](SceneRenderer& sr, int) {
        Material m;
        m.metallic = 1.0f;
        m.roughness = 0.18f;
        m.base_color = {0.9f, 0.9f, 0.9f, 1};
        for (int y = -2; y <= 2; ++y)
            for (int x = -4; x <= 4; ++x)
                sr.submit(a.sphere, m, math::Mat4::trs({0.7f * static_cast<float>(x), 0.7f * static_cast<float>(y), 0}, {}, {0.3f, 0.3f, 0.3f}));
    };
    for (const Config& c : configs()) {
        Rig rig(c, W, H, plain_settings);
        const auto still = rig.run(40, [&](int) { return lit(0); }, spheres, 16);
        const Frame ref = rig.reference(lit(0), spheres, 0);
        const Mask edges = edge_mask(ref, 12.0f);
        const Flicker fl = flicker(still, edges);
        auto m = base_metrics(rig);
        m["flicker_mean"] = fl.mean;
        m["flicker_p99"] = fl.p99;
        m["edge_mae"] = mae(still.back(), ref, edges);
        m["ssim"] = ssim(still.back(), ref);
        Rig orbit(c, W, H, plain_settings);
        const Sequence s = run_with_reference(orbit, 40, 16, lit, spheres);
        std::vector<Mask> masks;
        for (const Frame& r : s.ref) masks.push_back(edge_mask(r, 12.0f));
        const Flicker ef = error_flicker(s.out, s.ref, masks);
        m["orbit_error_step"] = ef.mean_step;
        m["orbit_error_step_p99"] = ef.p99;
        save_strip(c.name() + "_specular", {&still.back(), &ref});
        record({"specular", "spheres", c, m});
    }
}

// --- Shadow edges --------------------------------------------------------------------------------
TEST_CASE("gpu artifacts: shadow edge stability under camera motion") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    const auto view = [](int f) {
        View v = front_view();
        const float x = 0.01f * static_cast<float>(f);
        v.camera = Camera3D::look_at({x, 3.0f, 7.0f}, {x, 0.0f, 0.0f}, {0, 1, 0});
        v.sun.intensity = 3.0f;
        v.sun.shadows = true;
        v.sun.direction = {-0.6f, -0.45f, -0.3f};
        v.env.ambient_intensity = 0.15f;
        return v;
    };
    const SubmitFn scene = [&](SceneRenderer& sr, int) {
        Material ground;
        ground.roughness = 0.9f;
        ground.base_color = {0.8f, 0.8f, 0.8f, 1};
        sr.submit(a.plane, ground, math::Mat4::translation({0, 0, 0}));
        Material post;
        post.base_color = {0.8f, 0.3f, 0.2f, 1};
        for (int i = -4; i <= 4; ++i)
            sr.submit(a.cube, post, box({0.8f * static_cast<float>(i), 1.0f, -1.0f}, {0.05f, 2.0f, 0.05f}));
        sr.submit(a.cube, post, box({0, 2.0f, -1.0f}, {7.0f, 0.04f, 0.04f})); // a railing: a long thin shadow
    };
    for (const Config& c : configs()) {
        Rig rig(c, W, H, plain_settings);
        const auto still = rig.run(40, [&](int) { return view(0); }, scene, 16);
        const Frame ref = rig.reference(view(0), scene, 0);
        const Mask ground = rect_mask(ref, 0, static_cast<int>(H) / 2, static_cast<int>(W), static_cast<int>(H));
        const Mask shadow_edges = mask_and(edge_mask(ref, 6.0f), ground);
        const Flicker fl = flicker(still, shadow_edges);
        auto m = base_metrics(rig);
        m["flicker_mean"] = fl.mean;
        m["flicker_p99"] = fl.p99;
        m["edge_mae"] = mae(still.back(), ref, shadow_edges);
        // Under motion the shadow is fixed in the world, so its error against the per-frame
        // reference must not step from frame to frame (cascade texel snapping, jitter-fitted cascades).
        Rig pan(c, W, H, plain_settings);
        const Sequence s = run_with_reference(pan, 40, 16, view, scene);
        std::vector<Mask> masks;
        for (const Frame& r : s.ref) masks.push_back(mask_and(edge_mask(r, 6.0f), ground));
        const Flicker ef = error_flicker(s.out, s.ref, masks);
        m["pan_error_step"] = ef.mean_step;
        m["pan_error_step_p99"] = ef.p99;
        // The reference's own frame-to-frame change on the ground: shadow-map shimmer that no
        // amount of anti-aliasing removes (world-fixed shadows should change only by the pan).
        double ref_step = 0;
        for (std::size_t i = 1; i < s.ref.size(); ++i) ref_step += mae(s.ref[i], s.ref[i - 1], masks[i]);
        m["reference_step"] = ref_step / static_cast<double>(s.ref.size() - 1);
        save_strip(c.name() + "_shadows", {&still.back(), &ref});
        record({"shadow_edges", "sun", c, m});
    }
}

// --- Transparency and particles ------------------------------------------------------------------
TEST_CASE("gpu artifacts: ghosting behind glass and particles") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    for (const Config& c : configs()) {
        for (const float responsive : {0.0f, 1.0f}) {
            Rig rig(c, W, H, plain_settings);
            const SubmitFn bg = [&](SceneRenderer& sr, int) { submit_backdrop(sr, a, a.fine_checker, -1.0f); };
            const SubmitFn glass = [&, responsive](SceneRenderer& sr, int f) {
                Material m = unlit(1.0f);
                m.blend = MaterialBlend::Alpha;
                m.base_color = {0.9f, 0.95f, 1.0f, 0.45f};
                m.responsive = responsive;
                m.cast_shadows = false;
                sr.submit(a.cube, m, box({-2.4f + 0.25f * static_cast<float>(f), 0, 0.5f}, {1.0f, 2.5f, 0.02f}));
            };
            const TrailResult t = trail_test(rig, 20, [](int) { return front_view(); }, bg, glass,
                                             c.name() + (responsive > 0 ? "_glass_responsive" : "_glass"));
            record_trail("transparency", responsive > 0 ? "glass_responsive" : "glass", c, rig, t);
        }
        Rig rig(c, W, H, plain_settings);
        const SubmitFn bg = [&](SceneRenderer& sr, int) { submit_backdrop(sr, a, a.fine_checker, -1.0f); };
        const SubmitFn rain = [&](SceneRenderer& sr, int f) {
            std::vector<ParticleInstance> ps;
            for (int i = 0; i < 24; ++i) {
                const float x = -2.8f + 0.25f * static_cast<float>(i);
                const float y = 2.6f - std::fmod(0.35f * static_cast<float>(f) + 0.53f * static_cast<float>(i * 7 % 11), 5.2f);
                ParticleInstance p;
                p.position_size = {x, y, 0.5f, 0.06f};
                p.color = {1.2f, 1.2f, 1.3f, 0.8f};
                p.params = {0, 0, 0, 6.0f}; // streaks six times taller than wide, like rain
                ps.push_back(p);
            }
            math::Aabb b;
            b.expand({-3.5f, -3.5f, 0});
            b.expand({3.5f, 3.5f, 1});
            ParticleMaterial pm;
            pm.blend = ParticleBlend::Alpha;
            sr.submit_particles(ps, pm, b);
        };
        const TrailResult t = trail_test(rig, 20, [](int) { return front_view(); }, bg, rain, c.name() + "_rain");
        record_trail("particles", "rain_streaks", c, rig, t);
    }
}

// --- Reflections: water and mirrors ----------------------------------------------------------------
TEST_CASE("gpu artifacts: water and mirror reflection stability") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    const auto view = [](int f) {
        View v = front_view();
        const float x = 0.01f * static_cast<float>(f);
        v.camera = Camera3D::look_at({x, 1.5f, 7.0f}, {x, 0.4f, 0.0f}, {0, 1, 0});
        v.sun.intensity = 3.0f;
        v.sun.shadows = false;
        v.env.draw_sky = true;
        return v;
    };
    const SubmitFn pillars = [&](SceneRenderer& sr, int) {
        Material m;
        m.base_color = {0.9f, 0.5f, 0.2f, 1};
        for (int i = -3; i <= 3; ++i) sr.submit(a.cube, m, box({1.0f * static_cast<float>(i), 1.0f, -2.0f}, {0.08f, 2.0f, 0.08f}));
    };
    const auto water = [](SceneRenderer& sr, float time) {
        WaterSurface w;
        w.center = {0, 0, 0};
        w.half_extent = {12, 12};
        w.time = time;
        w.waves[0] = {{1, 0.3f}, 2.0f, 0.01f, 0.3f, 0.0f};
        sr.add_water(w);
    };
    for (const Config& c : configs()) {
        for (const bool animated : {false, true}) {
            const SubmitFn scene = [&, animated](SceneRenderer& sr, int f) {
                pillars(sr, f);
                water(sr, animated ? static_cast<float>(f) / 60.0f : 0.0f);
            };
            Rig rig(c, W, H, plain_settings);
            const auto still = rig.run(40, [&](int) { return view(0); }, scene, 16);
            const Frame ref = rig.reference(view(0), scene, 16);
            const Frame dry = rig.reference(view(0), pillars, 16);
            Mask surface(ref.size(), 0);
            for (std::size_t i = 0; i < ref.size(); ++i) surface[i] = std::abs(ref.display[i] - dry.display[i]) > 2.0f;
            auto m = base_metrics(rig);
            if (!animated) {
                const Flicker fl = flicker(still, surface);
                m["flicker_mean"] = fl.mean;
                m["flicker_p99"] = fl.p99;
                m["water_mae"] = mae(still.back(), ref, surface);
            }
            Rig pan(c, W, H, plain_settings);
            const Sequence s = run_with_reference(pan, 40, 16, view, scene);
            std::vector<Mask> masks(s.ref.size(), surface);
            const Flicker ef = error_flicker(s.out, s.ref, masks);
            m["pan_error_step"] = ef.mean_step;
            m["pan_error_step_p99"] = ef.p99;
            m["pan_water_mae"] = ef.mean;
            m["water_pixels"] = static_cast<double>(count(surface));
            m["planar_reflection"] = rig.renderer().stats().planar_reflection_draws > 0 ? 1.0 : 0.0;
            save_strip(c.name() + (animated ? "_water_waves" : "_water_still"), {&s.out.back(), &s.ref.back()});
            record({"reflections", animated ? "water_waves" : "water_still", c, m});
        }
        // A mirror reflecting a moving object: reflections have no motion vectors (ADR-0282).
        Rig rig(c, W, H, plain_settings);
        const SubmitFn wall = [&](SceneRenderer& sr, int) {
            submit_backdrop(sr, a, a.checker, -1.05f);
            MirrorSurface mr;
            mr.center = {0, 0, -1.0f};
            mr.normal = {0, 0, 1};
            mr.half_extent = {2.5f, 2.0f};
            mr.reflectance = 1.0f;
            sr.add_mirror(mr);
        };
        const SubmitFn mover = [&](SceneRenderer& sr, int f) {
            sr.submit(a.cube, unlit(1.0f), box({-2.0f + 0.2f * static_cast<float>(f), 0, 2.0f}, {0.6f, 1.2f, 0.3f}), 31);
        };
        const auto lit_front = [](int) {
            View v = front_view();
            v.camera = Camera3D::look_at({0.8f, 0.3f, 6}, {0, 0, 0}, {0, 1, 0});
            return v;
        };
        const TrailResult t = trail_test(rig, 20, lit_front, wall, mover, c.name() + "_mirror");
        record_trail("reflections", "mirror_moving_object", c, rig, t);
    }
}

// --- Dynamic resolution ------------------------------------------------------------------------------
TEST_CASE("gpu artifacts: render scale changes keep a stable image") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Assets a;
    const SubmitFn scene = [&](SceneRenderer& sr, int) {
        submit_backdrop(sr, a, a.checker, -1.0f);
        submit_fence(sr, a);
    };
    for (const Config& c : configs()) {
        if (c.scale != 1.0f) continue; // the sequence itself moves the scale
        std::map<std::string, std::map<std::string, double>> got;
        bool temporal = false;
        // legacy: before ADR-1292, the history kept its blend rate after the resolution rose
        for (const bool legacy : {false, true}) {
            Rig rig(c, W, H, [&](RenderSettings& s) {
                plain_settings(s);
                s.taa_rescale_recovery = !legacy;
            });
            RenderSettings s = rig.settings();
            std::vector<double> err;
            const Frame ref = rig.reference(front_view(), scene, 0);
            const Mask all = full_mask(ref);
            for (int f = 0; f < 60; ++f) {
                const float scale = f < 20 ? 1.0f : f < 40 ? 0.7f : 1.0f;
                if (s.render_scale != scale) {
                    s.render_scale = scale;
                    rig.renderer().set_settings(s);
                }
                err.push_back(mae(rig.step(front_view(), scene, f), ref, all));
                temporal = temporal || rig.renderer().stats().taa;
            }
            auto m = base_metrics(rig);
            m["mae_before"] = err[19];
            m["mae_drop_f0"] = err[20];
            m["mae_drop_f1"] = err[21];
            m["mae_reduced"] = err[39];
            m["mae_restore_f0"] = err[40];
            m["mae_restore_f1"] = err[41];
            m["mae_restore_f5"] = err[45];
            m["mae_after"] = err[59];
            m["spike_drop"] = err[20] - err[39];
            m["spike_restore"] = err[40] - err[59];
            record({"dynamic_resolution", legacy ? "1.0-0.7-1.0_legacy" : "1.0-0.7-1.0", c, m});
            got[legacy ? "legacy" : "recovery"] = m;
        }
        if (temporal) {
            // ADR-1292: back at full resolution the image sharpens within a few frames.
            CHECK(got["recovery"]["mae_restore_f5"] < got["legacy"]["mae_restore_f5"]);
        }
    }
}
