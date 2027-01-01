// SPDX-License-Identifier: Apache-2.0
// The `curve` script API over curve assets on disk (ADR-1158).
#include "gamut/script/script.hpp"

#include "doctest.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <ostream>
#include <string>

using namespace gamut;

namespace {

struct CurveDir {
    std::filesystem::path path;
    CurveDir() {
        path = std::filesystem::temp_directory_path() / ("gamut_curve_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::create_directories(path / "curves");
    }
    ~CurveDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    void write(const std::string& rel, const std::string& text) const {
        const auto p = path / rel;
        std::filesystem::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    }
};

std::unique_ptr<script::ScriptHost> host_for(const CurveDir& d) {
    script::HostOptions o;
    o.assets_root = d.path;
    auto h = script::ScriptHost::create(o);
    REQUIRE(h.ok());
    return std::move(h).value();
}

std::string eval_str(script::ScriptHost& h, const char* src) {
    auto r = h.eval(src);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    return r->as_string_or("<not a string>");
}

std::string eval_error(script::ScriptHost& h, const char* src) {
    auto r = h.eval(src);
    REQUIRE_FALSE(r.ok());
    return r.error().message;
}

const char* kRamp = R"({"format": "gamut.curve", "version": 1, "channels": [
    {"name": "r", "post": "loop", "keys": [{"t": 0, "v": 0, "interp": "linear"}, {"t": 2, "v": 1}]},
    {"name": "g", "keys": [{"t": 1, "v": 4, "interp": "constant"}, {"t": 3, "v": 8}]}]})";

} // namespace

TEST_CASE("script: curve API samples channels by name, index and all at once") {
    CurveDir d;
    d.write("curves/ramp.vcurve", kRamp);
    auto host = host_for(d);
    CHECK(eval_str(*host, "return tostring(curve.eval('curves/ramp', 1))") == "0.5");
    CHECK(eval_str(*host, "return tostring(curve.eval('curves/ramp.vcurve', 3, 'r'))") == "0.5"); // looped
    CHECK(eval_str(*host, "return tostring(curve.eval('curves/ramp', 2, 2))") == "4");
    CHECK(eval_str(*host, "local s = curve.sample('curves/ramp', 1) return s.r .. ',' .. s.g") == "0.5,4");
    CHECK(eval_str(*host, "local a, b = curve.range('curves/ramp') return a .. '-' .. b") == "0-3");
    CHECK(eval_str(*host, "return table.concat(curve.channels('curves/ramp'), ',')") == "r,g");
}

TEST_CASE("script: curve API errors name the file and reload edits") {
    CurveDir d;
    d.write("curves/ramp.vcurve", kRamp);
    d.write("curves/bad.vcurve", R"({"channels": [{"keys": [{"t": 0}]}]})");
    auto host = host_for(d);
    CHECK(eval_error(*host, "return curve.eval('curves/bad', 0)").find("curves/bad.vcurve") != std::string::npos);
    CHECK(eval_error(*host, "return curve.eval('curves/missing', 0)").find("curves/missing.vcurve") != std::string::npos);
    CHECK(eval_error(*host, "return curve.eval('curves/ramp', 0, 'b')").find("no channel 'b'") != std::string::npos);
    CHECK(eval_error(*host, "return curve.eval('curves/ramp', 0, 3)").find("2 channel(s)") != std::string::npos);
    CHECK(eval_error(*host, "return curve.eval('../outside', 0)").find("outside") != std::string::npos);
    d.write("curves/live.vcurve", R"({"channels": [{"keys": [{"t": 0, "v": 1}]}]})");
    CHECK(eval_str(*host, "return tostring(curve.eval('curves/live', 0))") == "1");
    d.write("curves/live.vcurve", R"({"channels": [{"keys": [{"t": 0, "v": 7}]}]})");
    std::filesystem::last_write_time(d.path / "curves/live.vcurve", std::filesystem::file_time_type::clock::now() + std::chrono::seconds(5));
    CHECK(eval_str(*host, "return tostring(curve.eval('curves/live', 0))") == "7");
    // Many calls in one frame look at the file once (ADR-1203) and still return the curve.
    CHECK(eval_str(*host, "local s = 0 for i = 1, 20000 do s += curve.eval('curves/live', 0) end return tostring(s)") == "140000");
    // A curve deleted after it was read this frame is gone on the next one.
    std::filesystem::remove(d.path / "curves/live.vcurve");
    CHECK(eval_error(*host, "return curve.eval('curves/live', 0)").find("curves/live.vcurve") != std::string::npos);
}
