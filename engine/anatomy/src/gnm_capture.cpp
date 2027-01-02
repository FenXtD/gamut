// SPDX-License-Identifier: Apache-2.0
// GNM performance capture: track I/O and solving (ADR-2632).
#include "gamut/anatomy/gnm_capture.hpp"

#include "gamut/core/json.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace gamut::anatomy::gnm {
namespace {

using math::Quat;
using math::Vec3;

bool read_floats(const json::Value& v, std::vector<float>& out, std::size_t expect) {
    if (!v.is_array()) return false;
    const json::Array& a = v.as_array();
    if (expect != 0 && a.size() != expect) return false;
    out.resize(a.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!a[i].is_number()) return false;
        out[i] = a[i].as_float();
        if (!std::isfinite(out[i])) return false;
    }
    return true;
}

bool read_vec3(const json::Value& v, Vec3& out) {
    std::vector<float> f;
    if (!read_floats(v, f, 3)) return false;
    out = {f[0], f[1], f[2]};
    return true;
}

bool parse_header(const json::Value& v, CaptureHeader& h, std::string& error) {
    if (!v.is_object() || v["format"].as_string_or("") != kCaptureFormat) {
        error = "not a gamut.gnm_capture track (the first line must be its header)";
        return false;
    }
    if (v["version"].as_int(0) != kCaptureVersion) {
        error = "unsupported gamut.gnm_capture version " + std::to_string(v["version"].as_int(0));
        return false;
    }
    h.source = v["source"].as_string_or("unknown");
    h.model = v["model"].as_string_or("");
    h.fps = v["fps"].as_number(30.0);
    if (!(h.fps > 0) || !std::isfinite(h.fps)) h.fps = 30.0;
    h.width = int(v["width"].as_int(0));
    h.height = int(v["height"].as_int(0));
    if (v["identity_order"].as_string_or("gnm_head") != "gnm_head") {
        error = "identity_order must be gnm_head";
        return false;
    }
    const std::string space = v["expression_space"].as_string_or("pca");
    if (space == "pca") h.expression_space = CaptureExpressionSpace::Pca;
    else if (space == "facs") h.expression_space = CaptureExpressionSpace::Facs;
    else {
        error = "unknown expression_space \"" + space + "\"";
        return false;
    }
    return true;
}

bool parse_frame(const json::Value& v, CaptureExpressionSpace space, CaptureFrame& f, std::string& error) {
    if (!v.is_object()) return error = "frame line is not an object", false;
    f.frame = v["frame"].as_int(0);
    f.time = v["t"].as_number(std::nan(""));
    if (!std::isfinite(f.time)) return error = "frame without a finite \"t\"", false;
    f.tracked = v["tracked"].as_bool(false);
    if (const json::Value* c = v.find("confidence"); c && c->is_number()) f.confidence = c->as_float();
    if (!f.tracked) return true;
    if (!read_floats(v["identity"], f.identity, kIdentityCount))
        return error = "tracked frame needs \"identity\" with " + std::to_string(kIdentityCount) + " numbers", false;
    const std::size_t ne = space == CaptureExpressionSpace::Pca ? kPcaExpressionCount : kExpressionCount;
    if (!read_floats(v["expression"], f.expression, ne))
        return error = "tracked frame needs \"expression\" with " + std::to_string(ne) + " numbers", false;
    const json::Value& r = v["rotations"];
    if (!r.is_array() || r.as_array().size() != kJointCount)
        return error = "tracked frame needs \"rotations\" with 4 axis-angle triples", false;
    for (std::size_t j = 0; j < kJointCount; ++j)
        if (!read_vec3(r[j], f.rotation[j])) return error = "malformed rotation triple", false;
    if (!read_vec3(v["translation"], f.translation)) return error = "tracked frame needs a \"translation\" triple", false;
    return true;
}

void append_floats(std::string& s, std::span<const float> v) {
    s += '[';
    char buf[32];
    for (std::size_t i = 0; i < v.size(); ++i) {
        std::snprintf(buf, sizeof buf, "%s%.7g", i ? "," : "", double(v[i]));
        s += buf;
    }
    s += ']';
}

std::string quote(std::string_view v) {
    std::string s = "\"";
    char buf[8];
    for (const char c : v) {
        if (c == '"' || c == '\\') s += '\\', s += c;
        else if (static_cast<unsigned char>(c) < 0x20) std::snprintf(buf, sizeof buf, "\\u%04x", unsigned(c)), s += buf;
        else s += c;
    }
    return s + '"';
}

Quat quat_from_axis_angle(Vec3 r) {
    const float a = math::length(r);
    return a > 1e-9f ? Quat::axis_angle(r * (1.0f / a), a) : Quat{};
}

Vec3 median3(std::vector<Vec3> v) {
    if (v.empty()) return {};
    auto med = [&](auto get) {
        std::vector<float> c;
        c.reserve(v.size());
        for (const Vec3& x : v) c.push_back(get(x));
        std::nth_element(c.begin(), c.begin() + std::ptrdiff_t(c.size() / 2), c.end());
        return c[c.size() / 2];
    };
    return {med([](Vec3 x) { return x.x; }), med([](Vec3 x) { return x.y; }), med([](Vec3 x) { return x.z; })};
}

float smoothstep(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

double second_difference_rms(const std::vector<SolvedFrame>& f, const std::vector<std::vector<float>>* raw) {
    double sum = 0;
    std::size_t n = 0;
    for (std::size_t i = 1; i + 1 < f.size(); ++i) {
        if (f[i - 1].state != CaptureState::Tracked || f[i].state != CaptureState::Tracked ||
            f[i + 1].state != CaptureState::Tracked)
            continue;
        const std::vector<float>& a = raw ? (*raw)[i - 1] : f[i - 1].arkit;
        const std::vector<float>& b = raw ? (*raw)[i] : f[i].arkit;
        const std::vector<float>& c = raw ? (*raw)[i + 1] : f[i + 1].arkit;
        double s = 0;
        for (std::size_t k = 0; k < b.size(); ++k) {
            const double d = double(a[k]) - 2.0 * double(b[k]) + double(c[k]);
            s += d * d;
        }
        sum += s / double(std::max<std::size_t>(1, b.size()));
        ++n;
    }
    return n ? std::sqrt(sum / double(n)) : 0.0;
}

} // namespace

// ---- Track I/O -----------------------------------------------------------------------------

CaptureParse parse_capture_track(std::string_view text) {
    CaptureParse out;
    CaptureLineReader reader;
    const bool ok = reader.feed(text) && reader.feed("\n");
    if (!ok) {
        out.error = reader.error();
        out.line = reader.lines();
        return out;
    }
    if (!reader.header()) {
        out.error = "empty track";
        return out;
    }
    CaptureTrack t;
    t.header = *reader.header();
    t.frames = reader.take_frames();
    out.track = std::move(t);
    return out;
}

std::string write_capture_track(const CaptureTrack& track) {
    const CaptureHeader& h = track.header;
    std::string s;
    char buf[96];
    s += "{\"format\":\"";
    s += kCaptureFormat;
    s += "\",\"version\":" + std::to_string(kCaptureVersion) + ",\"source\":" + quote(h.source) +
         ",\"model\":" + quote(h.model);
    std::snprintf(buf, sizeof buf, ",\"fps\":%.9g,\"width\":%d,\"height\":%d", h.fps, h.width, h.height);
    s += buf;
    s += ",\"identity_order\":\"gnm_head\",\"expression_space\":\"";
    s += h.expression_space == CaptureExpressionSpace::Pca ? "pca" : "facs";
    s += "\"}\n";
    for (const CaptureFrame& f : track.frames) {
        std::snprintf(buf, sizeof buf, "{\"frame\":%lld,\"t\":%.9g,\"tracked\":%s", static_cast<long long>(f.frame),
                      f.time, f.tracked ? "true" : "false");
        s += buf;
        if (f.confidence) {
            std::snprintf(buf, sizeof buf, ",\"confidence\":%.7g", double(*f.confidence));
            s += buf;
        }
        if (f.tracked) {
            s += ",\"identity\":";
            append_floats(s, f.identity);
            s += ",\"expression\":";
            append_floats(s, f.expression);
            s += ",\"rotations\":[";
            for (std::size_t j = 0; j < kJointCount; ++j) {
                if (j) s += ',';
                const Vec3 r = f.rotation[j];
                const float v[3] = {r.x, r.y, r.z};
                append_floats(s, v);
            }
            s += "],\"translation\":";
            const float tr[3] = {f.translation.x, f.translation.y, f.translation.z};
            append_floats(s, tr);
        }
        s += "}\n";
    }
    return s;
}

bool CaptureLineReader::feed(std::string_view bytes) {
    if (!error_.empty()) return false;
    pending_.append(bytes);
    std::size_t start = 0;
    for (;;) {
        const std::size_t nl = pending_.find('\n', start);
        if (nl == std::string::npos) break;
        std::string_view l(pending_.data() + start, nl - start);
        start = nl + 1;
        if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
        ++lines_;
        if (l.find_first_not_of(" \t") == std::string_view::npos) continue;
        if (!line(l)) {
            pending_.clear();
            return false;
        }
    }
    pending_.erase(0, start);
    return true;
}

bool CaptureLineReader::line(std::string_view text) {
    auto doc = json::parse(text);
    if (!doc.ok()) {
        error_ = "line " + std::to_string(lines_) + ": invalid JSON";
        return false;
    }
    if (!header_) {
        CaptureHeader h;
        if (!parse_header(*doc, h, error_)) return false;
        header_ = h;
        return true;
    }
    CaptureFrame f;
    if (!parse_frame(*doc, header_->expression_space, f, error_)) {
        error_ = "line " + std::to_string(lines_) + ": " + error_;
        return false;
    }
    if (f.time < last_time_) {
        error_ = "line " + std::to_string(lines_) + ": frame time goes backwards";
        return false;
    }
    last_time_ = f.time;
    frames_.push_back(std::move(f));
    return true;
}

std::vector<CaptureFrame> CaptureLineReader::take_frames() {
    std::vector<CaptureFrame> out;
    out.swap(frames_);
    return out;
}

// ---- Identity ------------------------------------------------------------------------------

std::vector<float> consensus_identity(const CaptureTrack& track, double* spread) {
    std::vector<const CaptureFrame*> t;
    for (const CaptureFrame& f : track.frames)
        if (f.tracked && f.identity.size() == kIdentityCount) t.push_back(&f);
    if (spread) *spread = 0;
    if (t.empty()) return {};
    std::vector<float> head(kIdentityCount), col(t.size());
    double mad_sum = 0;
    for (std::size_t k = 0; k < kIdentityCount; ++k) {
        for (std::size_t i = 0; i < t.size(); ++i) col[i] = t[i]->identity[k];
        std::nth_element(col.begin(), col.begin() + std::ptrdiff_t(col.size() / 2), col.end());
        const float m = col[col.size() / 2];
        head[k] = m;
        for (float& c : col) c = std::abs(c - m);
        std::nth_element(col.begin(), col.begin() + std::ptrdiff_t(col.size() / 2), col.end());
        mad_sum += col[col.size() / 2];
    }
    if (spread) *spread = mad_sum / double(kIdentityCount);
    return identity_from_head_variant(head);
}

// ---- Solver --------------------------------------------------------------------------------

CaptureSolver::CaptureSolver(const CaptureSolveOptions& options) : o_(options) {
    if (o_.neutral_head || o_.neutral_neck)
        calibrate(o_.neutral_neck.value_or(Vec3{}), o_.neutral_head.value_or(Vec3{}));
    reset();
}

void CaptureSolver::calibrate(Vec3 neck, Vec3 head) {
    neutral_neck_ = neck;
    neutral_head_ = head;
    calibrated_ = true;
}

void CaptureSolver::reset() {
    facs_f_.assign(kExpressionCount, capture::OneEuroFilter(o_.smoothing));
    arkit_f_.assign(anatomy::expression_names().size(), capture::OneEuroFilter(o_.smoothing));
    rot_f_.assign(8, capture::OneEuroFilter(o_.smoothing));
    warm_facs_.clear();
    warm_arkit_.clear();
    last_tracked_.reset();
    have_time_ = false;
    calib_head_.clear();
    calib_neck_.clear();
    prev_neck_ = prev_head_ = Quat{};
}

SolvedFrame CaptureSolver::push(const CaptureFrame& frame, CaptureExpressionSpace space) {
    const std::size_t na = anatomy::expression_names().size();
    SolvedFrame s;
    s.time = frame.time;
    const double dt = have_time_ ? frame.time - last_time_ : 0.0;
    last_time_ = frame.time;
    have_time_ = true;

    if (!frame.tracked) {
        if (!last_tracked_) {
            s.facs.assign(kExpressionCount, 0.0f);
            s.arkit.assign(na, 0.0f);
            s.state = CaptureState::Neutral;
            return s;
        }
        const double lost = frame.time - last_tracked_time_;
        SolvedFrame held = *last_tracked_;
        held.time = frame.time;
        held.facs_residual_m = held.arkit_residual_m = 0;
        if (lost <= o_.hold_seconds) {
            held.state = CaptureState::Held;
        } else {
            const float k = o_.fade_seconds > 0 ? smoothstep(float((lost - o_.hold_seconds) / o_.fade_seconds)) : 1.0f;
            for (float& w : held.facs) w *= 1.0f - k;
            for (float& w : held.arkit) w *= 1.0f - k;
            held.neck = math::slerp(held.neck, Quat{}, k);
            held.head = math::slerp(held.head, Quat{}, k);
            held.left_eye = held.left_eye * (1.0f - k);
            held.right_eye = held.right_eye * (1.0f - k);
            held.state = k >= 1.0f ? CaptureState::Neutral : CaptureState::Fading;
        }
        // Filters restart from the reacquired pose rather than sliding from a stale one.
        for (auto& f : facs_f_) f.reset();
        for (auto& f : arkit_f_) f.reset();
        for (auto& f : rot_f_) f.reset();
        return held;
    }

    // Calibration: the median of the first tracked head/neck turns.
    if (!calibrated_) {
        calib_neck_.push_back(frame.rotation[0]);
        calib_head_.push_back(frame.rotation[1]);
        if (int(calib_head_.size()) >= std::max(1, o_.calibration_frames))
            calibrate(median3(calib_neck_), median3(calib_head_));
    }
    const Vec3 nn = calibrated_ ? neutral_neck_ : median3(calib_neck_);
    const Vec3 nh = calibrated_ ? neutral_head_ : median3(calib_head_);

    // Expression: PCA -> FACS -> ARKit, warm-started from the previous frame.
    if (space == CaptureExpressionSpace::Pca && o_.pca_to_facs == PcaToFacs::Mapper) {
        s.facs = facs_from_pca_mapper(frame.expression);
        s.facs_residual_m = facs_pca_residual(s.facs, frame.expression);
    } else if (space == CaptureExpressionSpace::Pca) {
        FacsFromPcaOptions fo;
        fo.iterations = o_.facs_iterations;
        fo.warm_start = warm_facs_;
        FacsFromPca fit = facs_from_pca(frame.expression, fo);
        s.facs = std::move(fit.weights);
        s.facs_residual_m = fit.residual_m;
    } else {
        s.facs.assign(kExpressionCount, 0.0f);
        for (std::size_t e = 0; e < kExpressionCount && e < frame.expression.size(); ++e)
            s.facs[e] = std::clamp(frame.expression[e], 0.0f, 1.0f);
    }
    warm_facs_ = s.facs;
    s.left_eye = frame.rotation[2];
    s.right_eye = frame.rotation[3];
    const std::array<float, 8> look = eye_look_from_rotations(s.left_eye, s.right_eye);
    ArkitFromFacs ak = arkit_from_facs(s.facs, look, o_.facs_iterations, warm_arkit_);
    s.arkit = std::move(ak.weights);
    s.arkit_residual_m = ak.residual_m;
    warm_arkit_ = s.arkit;

    Quat neck = math::normalize(quat_from_axis_angle(nn).conjugate() * quat_from_axis_angle(frame.rotation[0]));
    Quat head = math::normalize(quat_from_axis_angle(nh).conjugate() * quat_from_axis_angle(frame.rotation[1]));
    // Quaternion continuity: q and -q are the same turn; keep the one nearest the last frame so
    // component-wise filtering never averages across the sign flip.
    auto dot = [](Quat a, Quat b) { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; };
    if (dot(neck, prev_neck_) < 0) neck = {-neck.x, -neck.y, -neck.z, -neck.w};
    if (dot(head, prev_head_) < 0) head = {-head.x, -head.y, -head.z, -head.w};

    if (o_.smooth) {
        for (std::size_t e = 0; e < s.facs.size(); ++e) s.facs[e] = std::clamp(facs_f_[e](s.facs[e], dt), 0.0f, 1.0f);
        for (std::size_t a = 0; a < s.arkit.size(); ++a) s.arkit[a] = std::clamp(arkit_f_[a](s.arkit[a], dt), 0.0f, 1.0f);
        float* q[8] = {&neck.x, &neck.y, &neck.z, &neck.w, &head.x, &head.y, &head.z, &head.w};
        for (int i = 0; i < 8; ++i) *q[i] = rot_f_[std::size_t(i)](*q[i], dt);
        neck = math::normalize(neck);
        head = math::normalize(head);
    }
    prev_neck_ = neck;
    prev_head_ = head;
    s.neck = neck;
    s.head = head;
    s.state = CaptureState::Tracked;
    last_tracked_ = s;
    last_tracked_time_ = frame.time;
    return s;
}

SolvedCapture solve_capture(const CaptureTrack& track, const CaptureSolveOptions& options) {
    SolvedCapture out;
    CaptureSolveOptions o = options;
    // Offline, calibrate from the whole take's first tracked frames before solving any frame.
    if (!o.neutral_head && !o.neutral_neck) {
        std::vector<Vec3> nk, hd;
        for (const CaptureFrame& f : track.frames) {
            if (!f.tracked) continue;
            nk.push_back(f.rotation[0]);
            hd.push_back(f.rotation[1]);
            if (int(hd.size()) >= std::max(1, o.calibration_frames)) break;
        }
        if (!hd.empty()) {
            o.neutral_neck = median3(nk);
            o.neutral_head = median3(hd);
        }
    }
    const auto t0 = std::chrono::steady_clock::now();
    CaptureSolver solver(o);
    out.frames.reserve(track.frames.size());
    for (const CaptureFrame& f : track.frames) out.frames.push_back(solver.push(f, track.header.expression_space));
    const auto t1 = std::chrono::steady_clock::now();
    out.neutral_head = solver.neutral_head();
    out.neutral_neck = solver.neutral_neck();
    out.identity = consensus_identity(track, &out.stats.identity_spread);

    CaptureStats& st = out.stats;
    st.frames = out.frames.size();
    std::size_t nres = 0;
    for (const SolvedFrame& f : out.frames) {
        switch (f.state) {
        case CaptureState::Tracked: ++st.tracked; break;
        case CaptureState::Held: ++st.held; break;
        case CaptureState::Fading: ++st.fading; break;
        case CaptureState::Neutral: ++st.neutral; break;
        }
        if (f.state != CaptureState::Tracked) continue;
        ++nres;
        st.mean_facs_residual_m += f.facs_residual_m;
        st.max_facs_residual_m = std::max(st.max_facs_residual_m, f.facs_residual_m);
        st.mean_arkit_residual_m += f.arkit_residual_m;
        st.max_arkit_residual_m = std::max(st.max_arkit_residual_m, f.arkit_residual_m);
    }
    if (nres) {
        st.mean_facs_residual_m /= double(nres);
        st.mean_arkit_residual_m /= double(nres);
    }
    st.solve_ms_per_frame = st.frames ? std::chrono::duration<double, std::milli>(t1 - t0).count() / double(st.frames) : 0;
    st.jitter_smoothed = second_difference_rms(out.frames, nullptr);
    if (o.smooth) {
        CaptureSolveOptions raw = o;
        raw.smooth = false;
        CaptureSolver rs(raw);
        std::vector<std::vector<float>> ra;
        ra.reserve(track.frames.size());
        for (const CaptureFrame& f : track.frames) ra.push_back(rs.push(f, track.header.expression_space).arkit);
        st.jitter_raw = second_difference_rms(out.frames, &ra);
    } else {
        st.jitter_raw = st.jitter_smoothed;
    }
    return out;
}

capture::FaceTrack face_track(const SolvedCapture& solved) {
    capture::FaceTrack t;
    const std::size_t na = anatomy::expression_names().size();
    t.format = "gnm_capture";
    t.present.assign(na, true);
    t.matched = std::uint32_t(na);
    if (solved.frames.empty()) return t;
    const double t0 = solved.frames.front().time;
    t.times.reserve(solved.frames.size());
    t.weights.reserve(solved.frames.size() * na);
    for (const SolvedFrame& f : solved.frames) {
        t.times.push_back(float(f.time - t0));
        for (std::size_t a = 0; a < na; ++a) t.weights.push_back(a < f.arkit.size() ? f.arkit[a] : 0.0f);
    }
    return t;
}

} // namespace gamut::anatomy::gnm
