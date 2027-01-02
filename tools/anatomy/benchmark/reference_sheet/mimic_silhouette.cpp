// SPDX-License-Identifier: Apache-2.0
// MIMIC body silhouettes for the reference-sheet benchmark (ADR-2651, docs/MIMIC_ASSESSMENT.md).
//
// Reads one request per line on stdin, "DESIGN.gbody OUT_PREFIX [POSE]", generates the body, poses it
// (default "relaxed": arms hanging at the sides, as on the reference sheet) and writes orthographic
// silhouettes OUT_PREFIX_front.pgm (looking along -z at x, y) and OUT_PREFIX_side.pgm (the body's
// left side, looking along -x at z, y: the front faces right, as on the sheet), with 0.75 mm per
// pixel (2400 rows). Replies "ok OUT_PREFIX EYE_ROW IPD" (the eyes' mask row and the inter-pupil
// distance in pixels) or "error ...". One process serves a whole fit, so the slider directions are
// derived once. Not part of the build; compile with
//   g++ -std=c++23 -O2 -pthread -Iengine/anatomy/include -Iengine/core/include -Iengine/groom/include \
//       -I<build>/engine/core/include tools/anatomy/benchmark/reference_sheet/mimic_silhouette.cpp \
//       <build>/engine/anatomy/libgamut_anatomy.a <build>/engine/core/libgamut_core.a
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/mimic.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
namespace mm = gamut::anatomy::mimic;
using math::Vec3;

namespace {
constexpr float kMetresPerPixel = 0.00075f;
constexpr int kWidth = 1200, kHeight = 2400; // 0.9 m x 1.8 m

// Fills every triangle projected by (u, v) = (pu(p), p.y) into an 8-bit mask; the floor (y = 0) is
// row kHeight - 1 and u = 0 is the middle column.
template <class U>
std::vector<unsigned char> raster(const std::vector<Vec3>& P, const std::vector<std::uint32_t>& I, U pu) {
    std::vector<unsigned char> m(std::size_t(kWidth) * kHeight, 0);
    const auto px = [&](const Vec3& p) {
        return std::pair{pu(p) / kMetresPerPixel + 0.5f * kWidth, float(kHeight - 1) - p.y / kMetresPerPixel};
    };
    for (std::size_t t = 0; t + 2 < I.size(); t += 3) {
        const auto [x0, y0] = px(P[I[t]]);
        const auto [x1, y1] = px(P[I[t + 1]]);
        const auto [x2, y2] = px(P[I[t + 2]]);
        const float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
        if (std::abs(area) < 1e-9f) continue;
        const int ax = std::max(0, int(std::floor(std::min({x0, x1, x2})))), bx = std::min(kWidth - 1, int(std::ceil(std::max({x0, x1, x2}))));
        const int ay = std::max(0, int(std::floor(std::min({y0, y1, y2})))), by = std::min(kHeight - 1, int(std::ceil(std::max({y0, y1, y2}))));
        for (int y = ay; y <= by; ++y)
            for (int x = ax; x <= bx; ++x) {
                const float cx = float(x) + 0.5f, cy = float(y) + 0.5f;
                const float w0 = ((x1 - cx) * (y2 - cy) - (x2 - cx) * (y1 - cy)) / area;
                const float w1 = ((x2 - cx) * (y0 - cy) - (x0 - cx) * (y2 - cy)) / area;
                if (w0 >= 0 && w1 >= 0 && w0 + w1 <= 1) m[std::size_t(y) * kWidth + std::size_t(x)] = 255;
            }
    }
    return m;
}

bool write_pgm(const std::string& path, const std::vector<unsigned char>& m) {
    std::ofstream f(path, std::ios::binary);
    f << "P5\n" << kWidth << " " << kHeight << "\n255\n";
    f.write(reinterpret_cast<const char*>(m.data()), std::streamsize(m.size()));
    return bool(f);
}

std::string serve(const std::string& gbody, const std::string& out, const std::string& pose_id) {
    std::ifstream in(gbody);
    if (!in) return "error cannot read " + gbody;
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    const auto parsed = mm::parse_text(text);
    Body body = mm::generate(parsed.design.resolve());
    std::vector<Vec3> X = body.positions, N;
    Vec3 eye[2]{};
    for (const Joint& j : body.joints) {
        if (j.name == "Eye.L") eye[0] = j.world_position;
        if (j.name == "Eye.R") eye[1] = j.world_position;
    }
    if (pose_id != "rest") {
        const auto pose = anatomy::pose(body, pose_id);
        if (!pose) return "error unknown pose " + pose_id;
        anatomy::skin(body, *pose, X, N);
    }
    // Stand the body on the floor and centre it, so both views share one frame.
    float lo = 1e9f, cx = 0, cz = 0;
    for (const Vec3& p : X) lo = std::min(lo, p.y), cx += p.x, cz += p.z;
    cx /= float(X.size()), cz /= float(X.size());
    float top = -1e9f, rest_top = -1e9f;
    for (const Vec3& p : X) top = std::max(top, p.y);
    for (const Vec3& p : body.positions) rest_top = std::max(rest_top, p.y);
    for (Vec3& p : X) p = {p.x - cx, p.y - lo, p.z - cz};
    // Eye row and inter-pupil distance in mask pixels, for head-size measures. The pose turns arms and
    // legs, not the head, so the eyes keep their rest offset below the highest skin point.
    const float eye_row = float(kHeight - 1) - (0.5f * (eye[0].y + eye[1].y) - rest_top + top - lo) / kMetresPerPixel;
    const float ipd = std::abs(eye[0].x - eye[1].x) / kMetresPerPixel;
    if (!write_pgm(out + "_front.pgm", raster(X, body.indices, [](const Vec3& p) { return p.x; })) ||
        !write_pgm(out + "_side.pgm", raster(X, body.indices, [](const Vec3& p) { return p.z; })))
        return "error cannot write " + out;
    char extra[64];
    std::snprintf(extra, sizeof extra, " %.2f %.2f", double(eye_row), double(ipd));
    return "ok " + out + extra;
}
} // namespace

int main() {
    mm::prepare_sliders();
    std::string line;
    while (std::getline(std::cin, line)) {
        std::istringstream ss(line);
        std::string gbody, out, pose = "relaxed";
        if (!(ss >> gbody >> out)) continue;
        ss >> pose;
        std::cout << serve(gbody, out, pose) << std::endl;
    }
    return 0;
}
