// SPDX-License-Identifier: Apache-2.0
// MIMIC photo face fit driver (ADR-0670): fits a head to a landmark file from
// detect_landmarks.py and prints the result as .gbody text plus expression weights.
//
//   photo_fit PHOTO.landmarks [preset=ID | gbody=START.gbody] [slider=NAME:V,...] [iterations=8] [face_limit=1] [no_expr] [overlay=OUT.txt]
//             [gnm=N (also solve GNM head components 0..N-1, ADR-2625)] [gnm_prior=0.02] [identity_prior=0.02] [face_prior=0.01]
//
// `overlay` writes "x y fx fy" per landmark (detected, fitted) for tools/anatomy/fit/overlay.py.
// Not part of the build; compile like tools/anatomy/review/mimic_look.cpp.
#include "gamut/anatomy/mimic_fit.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sstream>
#include <fstream>

using namespace gamut::anatomy;

int main(int argc, char** argv) {
    if (argc < 2) return std::fprintf(stderr, "usage: photo_fit PHOTO.landmarks [keys]\n"), 2;
    mimic::PhotoLandmarks ph;
    ph.expression.assign(expression_names().size(), 0.0f);
    FILE* f = std::fopen(argv[1], "r");
    if (!f) return std::fprintf(stderr, "cannot open %s\n", argv[1]), 1;
    char tag[64], name[64];
    while (std::fscanf(f, "%63s", tag) == 1) {
        if (!std::strcmp(tag, "p")) {
            float x = 0, y = 0;
            if (std::fscanf(f, "%f %f", &x, &y) == 2) ph.points.push_back({x, y});
        } else if (!std::strcmp(tag, "expr")) {
            float w = 0;
            if (std::fscanf(f, "%63s %f", name, &w) == 2)
                for (std::size_t i = 0; i < expression_names().size(); ++i)
                    if (expression_names()[i] == name) ph.expression[i] = w;
        } else if (!std::strcmp(tag, "w")) {
            int k = 0;
            float w = 0;
            if (std::fscanf(f, "%d %f", &k, &w) == 2) {
                if (ph.weights.empty()) ph.weights.assign(mimic::kPhotoLandmarkCount, 1.0f);
                if (k >= 0 && std::size_t(k) < ph.weights.size()) ph.weights[std::size_t(k)] = w;
            }
        } else {
            int a = 0, b = 0;
            if (std::fscanf(f, "%d %d", &a, &b) != 2) break;
        }
    }
    std::fclose(f);
    mimic::PhotoFitOptions o;
    mimic::Design d;
    std::string overlay;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        const auto e = a.find('=');
        const std::string k = a.substr(0, e), v = e == std::string::npos ? "" : a.substr(e + 1);
        if (k == "preset") {
            const mimic::Preset* p = mimic::find_preset(v);
            if (!p) return std::fprintf(stderr, "unknown preset %s\n", v.c_str()), 2;
            d = p->design;
        } else if (k == "gbody") { // start from a .gbody design (and pull towards it)
            std::ifstream in(v);
            if (!in) return std::fprintf(stderr, "cannot read %s\n", v.c_str()), 2;
            std::stringstream ss;
            ss << in.rdbuf();
            d = mimic::parse_text(ss.str()).design;
        } else if (k == "slider") { // name:value,... start sliders on top of the preset (mimic::sliders())
            for (std::size_t at = 0; at < v.size();) {
                const std::size_t comma = std::min(v.find(',', at), v.size());
                const std::string kv = v.substr(at, comma - at);
                const auto c = kv.find(':');
                const int si = mimic::slider_index(kv.substr(0, c));
                if (si < 0 || c == std::string::npos) return std::fprintf(stderr, "bad slider %s\n", kv.c_str()), 2;
                d.sliders.value[std::size_t(si)] = std::strtof(kv.c_str() + c + 1, nullptr);
                at = comma + 1;
            }
        } else if (k == "iterations") o.iterations = std::atoi(v.c_str());
        else if (k == "face_limit") o.face_limit = std::strtof(v.c_str(), nullptr);
        else if (k == "gnm") o.gnm_components = std::atoi(v.c_str()); // ADR-2625: also solve GNM head components 0..N-1
        else if (k == "gnm_prior") o.gnm_prior = std::strtof(v.c_str(), nullptr);
        else if (k == "identity_prior") o.identity_prior = std::strtof(v.c_str(), nullptr);
        else if (k == "face_prior") o.face_prior = std::strtof(v.c_str(), nullptr);
        else if (k == "identity_prior") o.identity_prior = std::strtof(v.c_str(), nullptr);
        else if (k == "face_prior") o.face_prior = std::strtof(v.c_str(), nullptr);
        else if (k == "expression_prior") o.expression_prior = std::strtof(v.c_str(), nullptr);
        else if (k == "no_expr") o.expression = false;
        else if (k == "channels") { // comma-separated ARKit names the fit may change
            for (std::size_t at = 0; at <= v.size();) {
                const std::size_t c = std::min(v.find(',', at), v.size());
                for (const std::string_view n : expression_names())
                    if (n == v.substr(at, c - at)) o.channels.push_back(n);
                at = c + 1;
            }
        } else if (k == "drop") { // comma-separated observed channels to ignore (set to 0)
            for (std::size_t at = 0; at <= v.size();) {
                const std::size_t c = std::min(v.find(',', at), v.size());
                for (std::size_t i = 0; i < expression_names().size(); ++i)
                    if (expression_names()[i] == v.substr(at, c - at)) ph.expression[i] = 0;
                at = c + 1;
            }
        }
        else if (k == "overlay") overlay = v;
        else return std::fprintf(stderr, "unknown option %s\n", k.c_str()), 2;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const mimic::PhotoFitResult r = mimic::fit_photo(ph, d.resolve(), o);
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    {
        float pitch = 0, yaw = 0, roll = 0; // camera-view angles of the head, degrees
        const gamut::math::Quat q = r.rotation;
        yaw = std::asin(std::clamp(2 * (q.w * q.y - q.z * q.x), -1.0f, 1.0f)) * 57.29578f;
        pitch = std::atan2(2 * (q.w * q.x + q.y * q.z), 1 - 2 * (q.x * q.x + q.y * q.y)) * 57.29578f;
        roll = std::atan2(2 * (q.w * q.z + q.x * q.y), 1 - 2 * (q.y * q.y + q.z * q.z)) * 57.29578f;
        std::fprintf(stderr, "head: yaw %.1f pitch %.1f roll %.1f deg, %.0f px/m\n", yaw, pitch, roll, r.scale);
    }
    std::fprintf(stderr, "fit: %d iterations, %.2f s, rms %.2f%% -> %.2f%% of eye spacing\n", r.iterations, s, r.rms_start, r.rms);
    mimic::Design out;
    out.raw = r.params;
    std::printf("%s", mimic::write_text(out).c_str());
    for (std::size_t i = 0; i < r.expression.size(); ++i)
        if (r.expression[i] > 0.01f) std::printf("# expr %.*s %.3f\n", int(expression_names()[i].size()), expression_names()[i].data(), r.expression[i]);
    if (!overlay.empty()) {
        FILE* g = std::fopen(overlay.c_str(), "w");
        for (std::size_t k = 0; k < r.projected.size() && g; ++k)
            std::fprintf(g, "%.2f %.2f %.2f %.2f\n", ph.points[k][0], ph.points[k][1], r.projected[k][0], r.projected[k][1]);
        if (g) std::fclose(g);
    }
    return 0;
}
