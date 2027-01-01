// SPDX-License-Identifier: Apache-2.0
// GpuCapture over a fake RenderDoc API table (ADR-0979): RenderDoc is not installed on CI, so
// the wrapper is exercised through the same function table RenderDoc hands out.
#include "gamut/platform/gpu_capture.hpp"

#include "renderdoc_app.h"

#include "doctest.h"

#include <filesystem>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using platform::GpuCapture;

namespace {
struct Fake {
    int triggers = 0;
    std::uint32_t multi = 0;
    std::string path_template;
    std::vector<std::string> files;
    int launches = 0;
    std::string launch_cmdline;
    std::uint32_t connected = 0;
    int shows = 0;
    std::uint32_t overlay_and = 0xffffffffu, overlay_or = 0;
};
Fake g;

void RENDERDOC_CC version(int* a, int* b, int* c) { *a = 1, *b = 6, *c = 0; }
void RENDERDOC_CC trigger() { ++g.triggers; }
void RENDERDOC_CC trigger_multi(uint32_t n) { g.multi = n; }
void RENDERDOC_CC set_template(const char* t) { g.path_template = t; }
const char* RENDERDOC_CC get_template() { return g.path_template.c_str(); }
uint32_t RENDERDOC_CC num_captures() { return static_cast<uint32_t>(g.files.size()); }
uint32_t RENDERDOC_CC get_capture(uint32_t i, char* name, uint32_t* len, uint64_t* when) {
    if (i >= g.files.size()) return 0;
    const std::string& f = g.files[i];
    if (len) *len = static_cast<uint32_t>(f.size() + 1);
    if (name) std::copy(f.c_str(), f.c_str() + f.size() + 1, name);
    if (when) *when = 1000 + i;
    return 1;
}
uint32_t RENDERDOC_CC is_connected() { return g.connected; }
uint32_t RENDERDOC_CC launch(uint32_t, const char* cmd) {
    ++g.launches;
    g.launch_cmdline = cmd ? cmd : "";
    return 1234;
}
uint32_t RENDERDOC_CC show() { return ++g.shows, 1u; }
void RENDERDOC_CC mask(uint32_t a, uint32_t o) { g.overlay_and = a, g.overlay_or = o; }

RENDERDOC_API_1_6_0 make_table() {
    RENDERDOC_API_1_6_0 t{};
    t.GetAPIVersion = version;
    t.TriggerCapture = trigger;
    t.TriggerMultiFrameCapture = trigger_multi;
    t.SetCaptureFilePathTemplate = set_template;
    t.GetCaptureFilePathTemplate = get_template;
    t.GetNumCaptures = num_captures;
    t.GetCapture = get_capture;
    t.IsTargetControlConnected = is_connected;
    t.LaunchReplayUI = launch;
    t.ShowReplayUI = show;
    t.MaskOverlayBits = mask;
    return t;
}
} // namespace

TEST_CASE("gpu capture: without RenderDoc every call reports why, nothing crashes (ADR-0979)") {
    GpuCapture none;
    CHECK_FALSE(none.available());
    CHECK_FALSE(none.status().empty());
    CHECK(none.trigger().error().code == ErrorCode::Unsupported);
    CHECK_FALSE(none.open_replay_ui());
    CHECK(none.captures().empty());
    CHECK(none.capture_template().empty());
    CHECK_FALSE(none.replay_ui_connected());
    none.set_overlay(true); // no-op

    // This machine has no RenderDoc in the process; AttachOnly must never load anything.
    GpuCapture attach = GpuCapture::connect(platform::GpuCaptureLoad::AttachOnly);
    if (!attach.available()) {
        CHECK(attach.status().find("not loaded") != std::string::npos);
        CHECK_FALSE(attach.loaded_by_us());
    }
    GpuCapture bad = GpuCapture::connect(platform::GpuCaptureLoad::Load, "/nonexistent/librenderdoc.so");
    if (!bad.available()) CHECK(bad.status().find("could not load") != std::string::npos);
    CHECK_FALSE(GpuCapture::library_candidates().empty());
}

TEST_CASE("gpu capture: triggers, names, lists and opens captures through the API table (ADR-0979)") {
    g = Fake{};
    RENDERDOC_API_1_6_0 table = make_table();
    GpuCapture cap = GpuCapture::from_api_table(&table, "launched from RenderDoc");
    REQUIRE(cap.available());
    CHECK(cap.status() == "RenderDoc API 1.6.0 (launched from RenderDoc)");
    // The overlay is hidden on connect: it would draw over Studio's menus.
    CHECK(g.overlay_and == 0u);
    cap.set_overlay(true);
    CHECK(g.overlay_or == static_cast<std::uint32_t>(eRENDERDOC_Overlay_Default));

    REQUIRE(cap.trigger());
    CHECK(g.triggers == 1);
    REQUIRE(cap.trigger(3));
    CHECK(g.multi == 3u);
    CHECK(cap.trigger(0).error().code == ErrorCode::InvalidArgument);
    CHECK(cap.trigger(11).error().code == ErrorCode::InvalidArgument);

    const auto dir = std::filesystem::temp_directory_path() / "gamut_gpu_capture_test" / "captures";
    std::filesystem::remove_all(dir.parent_path());
    REQUIRE(cap.set_capture_template((dir / "MyGame").string()));
    CHECK(std::filesystem::is_directory(dir));
    CHECK(cap.capture_template() == (dir / "MyGame").string());
    CHECK_FALSE(cap.set_capture_template(""));

    g.files = {(dir / "MyGame_frame120.rdc").string(), (dir / "MyGame_frame300.rdc").string()};
    const auto list = cap.captures();
    REQUIRE(list.size() == 2);
    CHECK(list[1].path == g.files[1]);
    CHECK(list[0].timestamp == 1000u);

    REQUIRE(cap.open_replay_ui(list[1].path));
    CHECK(g.launches == 1);
    CHECK(g.launch_cmdline == "\"" + list[1].path + "\"");
    // Already connected and no file: bring the existing UI forward rather than start another.
    g.connected = 1;
    CHECK(cap.replay_ui_connected());
    REQUIRE(cap.open_replay_ui());
    CHECK(g.shows == 1);
    CHECK(g.launches == 1);
    std::filesystem::remove_all(dir.parent_path());
}
