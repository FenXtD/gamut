// SPDX-License-Identifier: Apache-2.0
// MIMIC Capture (ADR-0623): BVH and ARKit face tracks onto an anatomy::Body. See capture.hpp.
#include "gamut/anatomy/capture.hpp"
#include "gamut/anatomy/gnm_capture.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <format>
#include <limits>
#include <string>

namespace gamut::anatomy::capture {
using math::Quat;
using math::Vec3;

namespace {

constexpr float kDeg = 3.14159265358979f / 180.0f;

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// "mixamorig:LeftArm" -> "leftarm"; "Armature|mixamorig1_LeftArm" -> "leftarm".
std::string normalize_name(std::string_view name) {
    const std::size_t colon = name.find_last_of(":|");
    if (colon != std::string_view::npos) name.remove_prefix(colon + 1);
    std::string s = lower(name);
    for (const std::string_view prefix : {"mixamorig1_", "mixamorig_", "mixamorig"}) {
        if (s.starts_with(prefix) && s.size() > prefix.size()) {
            s.erase(0, prefix.size());
            break;
        }
    }
    return s;
}

Quat from_to(Vec3 a, Vec3 b) {
    a = math::normalize(a);
    b = math::normalize(b);
    const float d = math::dot(a, b);
    if (d > 0.999999f) return {};
    if (d < -0.999999f) {
        Vec3 axis = math::cross({1, 0, 0}, a);
        if (math::dot(axis, axis) < 1e-6f) axis = math::cross({0, 1, 0}, a);
        return Quat::axis_angle(axis, 3.14159265f);
    }
    const Vec3 c = math::cross(a, b);
    return math::normalize(Quat{c.x, c.y, c.z, 1.0f + d});
}

Quat channel_rotation(Channel c, float degrees) {
    const float r = degrees * kDeg;
    switch (c) {
    case Channel::XRotation: return Quat::axis_angle({1, 0, 0}, r);
    case Channel::YRotation: return Quat::axis_angle({0, 1, 0}, r);
    case Channel::ZRotation: return Quat::axis_angle({0, 0, 1}, r);
    default: return {};
    }
}

// ---- Tokeniser over the BVH text ----
struct Tokens {
    std::string_view text;
    std::size_t at{0};
    std::string_view next() {
        while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at]))) ++at;
        const std::size_t start = at;
        while (at < text.size() && !std::isspace(static_cast<unsigned char>(text[at]))) ++at;
        return text.substr(start, at - start);
    }
    // The rest of the line (joint names may contain spaces in some exporters).
    std::string_view line() {
        while (at < text.size() && (text[at] == ' ' || text[at] == '\t')) ++at;
        const std::size_t start = at;
        while (at < text.size() && text[at] != '\n' && text[at] != '\r') ++at;
        std::string_view s = text.substr(start, at - start);
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
        return s;
    }
};

bool to_float(std::string_view s, float& out) {
    if (s.empty()) return false;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size() && std::isfinite(out);
}
bool to_double(std::string_view s, double& out) {
    if (s.empty()) return false;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size() && std::isfinite(out);
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

// ---- Joint matching ----
// One body joint: the source names that can drive it (normalised, first present wins), the body
// child whose direction aligns the bone (empty = keep the source's rotation delta on the body's
// rest: spine, neck, head; or reuse the parent's alignment: leaves).
struct Rule {
    std::string target;
    std::string dir_child;
    bool chain{false};
    std::vector<std::string> aliases;
};

std::vector<Rule> make_rules() {
    std::vector<Rule> r;
    r.push_back({"Hips", "", true, {"hips", "pelvis", "hip"}});
    r.push_back({"Spine", "", true, {"spine", "spine_01", "spine1", "spine01", "lowerback"}});
    r.push_back({"Chest", "", true, {"spine3", "spine_05", "spine_04", "spine_03", "spine2", "upperchest", "chest", "spine02", "spine1"}});
    r.push_back({"Neck", "", true, {"neck", "neck_01", "neck1", "neck01"}});
    r.push_back({"Head", "", true, {"head"}});
    for (int side = 0; side < 2; ++side) {
        const std::string S = side == 0 ? ".L" : ".R";
        const std::string w = side == 0 ? "left" : "right";
        const std::string u = side == 0 ? "_l" : "_r";
        const std::string p = side == 0 ? "l_" : "r_";
        const std::string st = lower(S); // ".l"
        const auto add = [&](const std::string& target, const std::string& child, std::vector<std::string> names) {
            names.push_back(lower(target) + st);
            r.push_back({target + S, child.empty() ? std::string{} : child + S, false, std::move(names)});
        };
        add("Shoulder", "UpperArm", {w + "shoulder", w + "_collar", "clavicle" + u, p + "clavicle", w + "clavicle"});
        add("UpperArm", "LowerArm", {w + "arm", w + "_shoulder", "upperarm" + u, w + "upperarm", p + "upperarm"});
        add("LowerArm", "Hand", {w + "forearm", w + "_elbow", "lowerarm" + u, w + "lowerarm", p + "forearm"});
        add("Hand", "Middle1", {w + "hand", w + "_wrist", "hand" + u, p + "hand"});
        add("UpperLeg", "LowerLeg", {w + "upleg", w + "_hip", "thigh" + u, w + "upperleg", w + "thigh", p + "thigh"});
        add("LowerLeg", "Foot", {w + "leg", w + "_knee", "calf" + u, w + "lowerleg", w + "shin", p + "calf"});
        add("Foot", "Toe", {w + "foot", w + "_ankle", "foot" + u, p + "foot"});
        add("Toe", "", {w + "toebase", w + "_foot", "ball" + u, w + "toe", w + "toes", p + "toe"});
        for (const std::string finger : {"Thumb", "Index", "Middle", "Ring", "Pinky"}) {
            const std::string f = lower(finger);
            const std::string smpl = f == "pinky" ? "pinky" : f;
            for (int k = 1; k <= 3; ++k) {
                const std::string n = std::to_string(k);
                const std::string child = k < 3 ? finger + std::to_string(k + 1) : std::string{};
                std::vector<std::string> names{w + "hand" + f + n, w + "_" + smpl + n, f + "_0" + n + u, w + f + n,
                                               f == "pinky" ? w + "handlittle" + n : std::string{}};
                add(finger + n, child, std::move(names));
            }
        }
    }
    return r;
}

int find_body_joint(const Body& body, std::string_view name) {
    for (std::size_t j = 0; j < body.joints.size(); ++j)
        if (body.joints[j].name == name) return int(j);
    return -1;
}

void source_world(const Bvh& bvh, const std::vector<Quat>& lr, const std::vector<Vec3>& lt, std::vector<Quat>& wr,
                  std::vector<Vec3>& wt) {
    const std::size_t n = bvh.joints.size();
    wr.resize(n);
    wt.resize(n);
    for (std::size_t j = 0; j < n; ++j) {
        const int p = bvh.joints[j].parent;
        if (p < 0) {
            wr[j] = lr[j];
            wt[j] = lt[j];
        } else {
            wr[j] = math::normalize(wr[std::size_t(p)] * lr[j]);
            wt[j] = wt[std::size_t(p)] + wr[std::size_t(p)].rotate(lt[j]);
        }
    }
}

float lerp(float a, float b, float t) { return a + (b - a) * t; }

} // namespace

// ---------------------------------------------------------------------------------------------
BvhResult parse_bvh(std::string_view text) {
    BvhResult out;
    Bvh b;
    Tokens t{text};
    const auto fail = [&](std::string message) {
        out.error = std::move(message);
        return out;
    };
    if (t.next() != "HIERARCHY") return fail("not a BVH file (no HIERARCHY)");
    std::vector<int> stack; // open joints; -2 marks an End Site block
    std::uint32_t channels = 0;
    for (;;) {
        const std::string_view tok = t.next();
        if (tok.empty()) return fail("unexpected end of the hierarchy");
        if (tok == "ROOT" || tok == "JOINT") {
            if (tok == "ROOT" && !stack.empty()) return fail("ROOT inside another joint");
            if (tok == "JOINT" && (stack.empty() || stack.back() < 0)) return fail("JOINT outside a joint");
            BvhJoint j;
            j.name = std::string(t.line());
            if (j.name.empty()) return fail("joint without a name");
            j.parent = stack.empty() ? -1 : stack.back();
            if (t.next() != "{") return fail(std::format("expected '{{' after joint {}", j.name));
            stack.push_back(int(b.joints.size()));
            b.joints.push_back(std::move(j));
            if (b.joints.size() > 4096) return fail("more than 4096 joints");
        } else if (tok == "End") {
            if (t.next() != "Site" || t.next() != "{") return fail("malformed End Site");
            if (stack.empty() || stack.back() < 0) return fail("End Site outside a joint");
            stack.push_back(-2 - stack.back()); // remember the owner
        } else if (tok == "OFFSET") {
            Vec3 o;
            for (int k = 0; k < 3; ++k)
                if (!to_float(t.next(), o[k])) return fail("OFFSET needs three numbers");
            if (stack.empty()) return fail("OFFSET outside a joint");
            if (stack.back() >= 0) b.joints[std::size_t(stack.back())].offset = o;
            else {
                BvhJoint& owner = b.joints[std::size_t(-2 - stack.back())];
                owner.end_site = o;
                owner.has_end_site = true;
            }
        } else if (tok == "CHANNELS") {
            if (stack.empty() || stack.back() < 0) return fail("CHANNELS outside a joint");
            int n = 0;
            const std::string_view cn = t.next();
            if (std::from_chars(cn.data(), cn.data() + cn.size(), n).ec != std::errc{} || n < 0 || n > 6)
                return fail("CHANNELS count must be 0..6");
            BvhJoint& j = b.joints[std::size_t(stack.back())];
            j.first_channel = channels;
            for (int k = 0; k < n; ++k) {
                const std::string_view c = t.next();
                Channel ch;
                if (iequals(c, "Xposition")) ch = Channel::XPosition;
                else if (iequals(c, "Yposition")) ch = Channel::YPosition;
                else if (iequals(c, "Zposition")) ch = Channel::ZPosition;
                else if (iequals(c, "Xrotation")) ch = Channel::XRotation;
                else if (iequals(c, "Yrotation")) ch = Channel::YRotation;
                else if (iequals(c, "Zrotation")) ch = Channel::ZRotation;
                else return fail(std::format("unknown channel '{}'", c));
                j.channels.push_back(ch);
            }
            channels += std::uint32_t(n);
        } else if (tok == "}") {
            if (stack.empty()) return fail("unbalanced '}'");
            stack.pop_back();
        } else if (tok == "MOTION") {
            if (!stack.empty()) return fail("MOTION before the hierarchy closed");
            break;
        } else {
            return fail(std::format("unexpected '{}' in the hierarchy", tok));
        }
    }
    if (b.joints.empty()) return fail("no joints");
    b.channel_count = channels;
    if (t.next() != "Frames:") return fail("expected 'Frames:'");
    {
        const std::string_view fs = t.next();
        std::uint32_t frames = 0;
        if (std::from_chars(fs.data(), fs.data() + fs.size(), frames).ec != std::errc{}) return fail("bad frame count");
        if (std::uint64_t(frames) * channels > 200'000'000ull) return fail("motion too large");
        b.frames = frames;
    }
    if (t.next() != "Frame" || t.next() != "Time:") return fail("expected 'Frame Time:'");
    if (!to_double(t.next(), b.frame_time) || b.frame_time <= 0) return fail("Frame Time must be positive");
    // Each value takes at least a character and a separator: a short file claiming millions of
    // frames fails here instead of first allocating up to 800 MB (ADR-1416).
    if (std::uint64_t(b.frames) * channels > (t.text.size() - t.at + 1) / 2)
        return fail(std::format("frame data is truncated ({} frames of {} channels declared)", b.frames, channels));
    b.values.resize(std::size_t(b.frames) * channels);
    for (std::size_t i = 0; i < b.values.size(); ++i)
        if (!to_float(t.next(), b.values[i]))
            return fail(std::format("frame {} has a bad or missing value", i / std::max<std::uint32_t>(channels, 1)));
    out.bvh = std::move(b);
    return out;
}

void evaluate_bvh(const Bvh& bvh, std::uint32_t frame, std::vector<Quat>& rotation, std::vector<Vec3>& translation) {
    const std::size_t n = bvh.joints.size();
    rotation.assign(n, Quat{});
    translation.resize(n);
    const float* row = bvh.frames ? bvh.values.data() + std::size_t(std::min(frame, bvh.frames - 1)) * bvh.channel_count : nullptr;
    for (std::size_t j = 0; j < n; ++j) {
        const BvhJoint& J = bvh.joints[j];
        Vec3 t = J.offset;
        Quat q;
        if (row) {
            for (std::size_t c = 0; c < J.channels.size(); ++c) {
                const float v = row[J.first_channel + c];
                switch (J.channels[c]) {
                case Channel::XPosition: t.x = v; break;
                case Channel::YPosition: t.y = v; break;
                case Channel::ZPosition: t.z = v; break;
                default: q = q * channel_rotation(J.channels[c], v); break;
                }
            }
        }
        rotation[j] = math::normalize(q);
        translation[j] = t;
    }
}

// ---------------------------------------------------------------------------------------------
FaceResult parse_face(std::string_view text) {
    FaceResult out;
    // A GNM capture track (ADR-2632): solved to ARKit channels with the default options.
    if (const std::size_t open = text.find_first_not_of(" \t\r\n");
        open != std::string_view::npos && text[open] == '{' &&
        text.substr(0, text.find('\n')).find(gnm::kCaptureFormat) != std::string_view::npos) {
        const gnm::CaptureParse cp = gnm::parse_capture_track(text);
        if (!cp.track) {
            out.error = cp.error;
            return out;
        }
        out.track = gnm::face_track(gnm::solve_capture(*cp.track));
        return out;
    }
    const auto names = expression_names();
    const std::size_t E = names.size();
    // Split into lines; drop '#' comments (rgbmocap_face_v1) and blank lines.
    std::vector<std::string_view> lines;
    bool rgbmocap = false;
    for (std::size_t at = 0; at < text.size();) {
        std::size_t end = text.find('\n', at);
        if (end == std::string_view::npos) end = text.size();
        std::string_view l = text.substr(at, end - at);
        at = end + 1;
        if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
        if (l.empty()) continue;
        if (l.front() == '#') {
            if (l.find("rgbmocap_face_v1") != std::string_view::npos) rgbmocap = true;
            continue;
        }
        lines.push_back(l);
    }
    if (lines.size() < 2) {
        out.error = "no header and data rows";
        return out;
    }
    const char sep = lines[0].find('\t') != std::string_view::npos ? '\t' : (lines[0].find(',') != std::string_view::npos ? ',' : ';');
    const auto split = [&](std::string_view l) {
        std::vector<std::string_view> cells;
        std::size_t at = 0;
        for (;;) {
            const std::size_t e = l.find(sep, at);
            std::string_view c = l.substr(at, e == std::string_view::npos ? std::string_view::npos : e - at);
            while (!c.empty() && (c.front() == ' ' || c.front() == '"')) c.remove_prefix(1);
            while (!c.empty() && (c.back() == ' ' || c.back() == '"')) c.remove_suffix(1);
            cells.push_back(c);
            if (e == std::string_view::npos) break;
            at = e + 1;
        }
        return cells;
    };
    const std::vector<std::string_view> header = split(lines[0]);
    FaceTrack track;
    track.present.assign(E, false);
    std::vector<int> column_of(E, -1);
    int time_col = -1, timecode_col = -1, frame_col = -1;
    for (std::size_t c = 0; c < header.size(); ++c) {
        const std::string h = lower(header[c]);
        if (h == "timecode") timecode_col = int(c);
        else if (h == "export_seconds" || h == "time" || h == "seconds" || h == "timestamp" || h == "t") {
            if (time_col < 0) time_col = int(c);
        } else if (h == "export_frame" || h == "frame") {
            if (frame_col < 0) frame_col = int(c);
        }
        for (std::size_t e = 0; e < E; ++e)
            if (column_of[e] < 0 && iequals(header[c], names[e])) {
                column_of[e] = int(c);
                track.present[e] = true;
                ++track.matched;
            }
    }
    if (track.matched == 0) {
        out.error = "no ARKit blend shape columns in the header";
        return out;
    }
    track.format = timecode_col >= 0 ? "live_link_csv" : rgbmocap ? "rgbmocap_face_v1" : "csv";
    // Live Link timecodes are HH:MM:SS:FF(.sub): 60 fps when any frame field reaches 30.
    double tc_fps = 30;
    if (timecode_col >= 0) {
        for (std::size_t r = 1; r < lines.size(); ++r) {
            const auto cells = split(lines[r]);
            if (std::size_t(timecode_col) >= cells.size()) continue;
            const std::string_view tc = cells[std::size_t(timecode_col)];
            const std::size_t last = tc.find_last_of(':');
            if (last == std::string_view::npos) continue;
            double ff = 0;
            std::string_view fstr = tc.substr(last + 1);
            if (const std::size_t dot = fstr.find('.'); dot != std::string_view::npos) fstr = fstr.substr(0, dot);
            if (to_double(fstr, ff) && ff >= 30) tc_fps = 60;
        }
    }
    std::vector<float> held(E, 0.0f);
    std::vector<bool> seen(E, false);
    std::vector<std::vector<std::size_t>> backfill(E); // rows before a channel's first value
    double t0 = 0;
    bool first = true;
    for (std::size_t r = 1; r < lines.size(); ++r) {
        const auto cells = split(lines[r]);
        double t = double(track.times.size()) / 30.0;
        if (timecode_col >= 0 && std::size_t(timecode_col) < cells.size()) {
            const std::string_view tc = cells[std::size_t(timecode_col)];
            double parts[4]{0, 0, 0, 0};
            std::size_t at = 0;
            int k = 0;
            for (; k < 4 && at <= tc.size(); ++k) {
                const std::size_t e = tc.find(':', at);
                if (!to_double(tc.substr(at, e == std::string_view::npos ? std::string_view::npos : e - at), parts[k])) break;
                if (e == std::string_view::npos) {
                    ++k;
                    break;
                }
                at = e + 1;
            }
            if (k < 4) {
                out.error = std::format("row {}: bad timecode '{}'", r + 1, tc);
                return out;
            }
            t = parts[0] * 3600 + parts[1] * 60 + parts[2] + parts[3] / tc_fps;
        } else if (time_col >= 0 && std::size_t(time_col) < cells.size()) {
            if (!to_double(cells[std::size_t(time_col)], t)) {
                out.error = std::format("row {}: bad time '{}'", r + 1, cells[std::size_t(time_col)]);
                return out;
            }
        } else if (frame_col >= 0 && std::size_t(frame_col) < cells.size()) {
            double f = 0;
            if (!to_double(cells[std::size_t(frame_col)], f)) {
                out.error = std::format("row {}: bad frame", r + 1);
                return out;
            }
            t = f / 30.0;
        }
        if (first) {
            t0 = t;
            first = false;
        }
        const float rel = float(t - t0);
        if (!track.times.empty() && rel <= track.times.back()) continue; // duplicate or reversed time: skip the row
        const std::size_t row = track.times.size();
        track.times.push_back(rel);
        track.weights.resize(track.weights.size() + E, 0.0f);
        for (std::size_t e = 0; e < E; ++e) {
            if (column_of[e] < 0) continue;
            float v = 0;
            const std::size_t c = std::size_t(column_of[e]);
            if (c < cells.size() && to_float(cells[c], v)) {
                v = std::clamp(v, -1.0f, 2.0f);
                if (!seen[e]) {
                    for (const std::size_t b : backfill[e]) track.weights[b * E + e] = v;
                    backfill[e].clear();
                    seen[e] = true;
                }
                held[e] = v;
            } else if (!seen[e]) {
                backfill[e].push_back(row);
            }
            track.weights[row * E + e] = held[e];
        }
    }
    if (track.times.empty()) {
        out.error = "no data rows";
        return out;
    }
    out.track = std::move(track);
    return out;
}

// ---------------------------------------------------------------------------------------------
Clip retarget(const Body& body, const Bvh& bvh, const RetargetOptions& options, RetargetReport* report) {
    RetargetReport local_report;
    RetargetReport& rep = report ? *report : local_report;
    rep = {};
    Clip clip;
    const std::size_t J = body.joints.size();
    const std::size_t S = bvh.joints.size();
    if (J == 0 || S == 0 || bvh.frames == 0) {
        rep.warning = "empty body or motion";
        return clip;
    }
    // Map body joints to source joints.
    std::vector<std::string> src_names(S);
    for (std::size_t s = 0; s < S; ++s) src_names[s] = normalize_name(bvh.joints[s].name);
    const auto find_src = [&](const std::string& n) -> int {
        for (std::size_t s = 0; s < S; ++s)
            if (src_names[s] == n) return int(s);
        return -1;
    };
    const std::vector<Rule> rules = make_rules();
    std::vector<int> src_of(J, -1);
    std::vector<int> dir_child(J, -1);
    std::vector<bool> chain(J, false);
    std::vector<bool> used(S, false);
    for (const Rule& r : rules) {
        const int j = find_body_joint(body, r.target);
        if (j < 0) continue;
        chain[std::size_t(j)] = r.chain;
        if (!r.dir_child.empty()) dir_child[std::size_t(j)] = find_body_joint(body, r.dir_child);
        for (const std::string& a : r.aliases) {
            if (a.empty()) continue;
            const int s = find_src(a);
            if (s >= 0 && !used[std::size_t(s)]) {
                src_of[std::size_t(j)] = s;
                used[std::size_t(s)] = true;
                break;
            }
        }
    }
    for (std::size_t j = 0; j < J; ++j) {
        if (src_of[j] >= 0) rep.mapped.push_back(body.joints[j].name + " <- " + bvh.joints[std::size_t(src_of[j])].name);
        else rep.unmapped.push_back(body.joints[j].name);
    }
    for (std::size_t s = 0; s < S; ++s)
        if (!used[s]) rep.unused.push_back(bvh.joints[s].name);
    const int hips = find_body_joint(body, "Hips");
    // Source rest pose: identity rotations, offsets only.
    std::vector<Quat> rest_lr(S), lr;
    std::vector<Vec3> rest_lt(S), lt;
    for (std::size_t s = 0; s < S; ++s) rest_lt[s] = bvh.joints[s].offset;
    std::vector<Quat> rest_wr, wr;
    std::vector<Vec3> rest_wt, wt;
    source_world(bvh, rest_lr, rest_lt, rest_wr, rest_wt);
    // Units: thigh + shin length on the source.
    const auto src_leg = [&]() -> float {
        float best = 0;
        for (const char* side : {"UpperLeg.L", "UpperLeg.R"}) {
            const int u = find_body_joint(body, side);
            if (u < 0 || src_of[std::size_t(u)] < 0) continue;
            const int l = find_body_joint(body, std::string(side).replace(0, 8, "LowerLeg"));
            const int f = find_body_joint(body, std::string(side).replace(0, 8, "Foot"));
            if (l < 0 || f < 0 || src_of[std::size_t(l)] < 0 || src_of[std::size_t(f)] < 0) continue;
            const float len = math::length(rest_wt[std::size_t(src_of[std::size_t(l)])] - rest_wt[std::size_t(src_of[std::size_t(u)])]) +
                              math::length(rest_wt[std::size_t(src_of[std::size_t(f)])] - rest_wt[std::size_t(src_of[std::size_t(l)])]);
            best = std::max(best, len);
        }
        return best;
    }();
    float body_leg = 0;
    {
        const int u = find_body_joint(body, "UpperLeg.L"), l = find_body_joint(body, "LowerLeg.L"), f = find_body_joint(body, "Foot.L");
        if (u >= 0 && l >= 0 && f >= 0)
            body_leg = math::length(body.joints[std::size_t(l)].world_position - body.joints[std::size_t(u)].world_position) +
                       math::length(body.joints[std::size_t(f)].world_position - body.joints[std::size_t(l)].world_position);
    }
    float unit = options.unit_scale;
    if (!(unit > 0)) unit = src_leg > 3.0f ? 0.01f : 1.0f;
    rep.unit_scale = unit;
    float root_scale = src_leg > 0 && body_leg > 0 ? body_leg / (src_leg * unit) : 1.0f;
    if (!std::isfinite(root_scale) || root_scale <= 0) root_scale = 1.0f;
    rep.root_scale = root_scale;
    if (src_leg <= 0) rep.warning = "no thigh/shin/foot joints matched: the root moves unscaled";
    if (hips < 0 || src_of[std::size_t(hips)] < 0) rep.warning = "no hips joint matched: the root stays at rest";

    const Quat yaw = Quat::axis_angle({0, 1, 0}, options.yaw_degrees * kDeg);
    // Alignment per body joint: source rest bone direction onto the body's rest bone direction.
    std::vector<Quat> align_inv(J, Quat{});
    for (std::size_t j = 0; j < J; ++j) {
        const int p = body.joints[j].parent;
        if (p >= 0) align_inv[j] = align_inv[std::size_t(p)]; // leaves reuse the parent's
        if (chain[j]) {
            align_inv[j] = Quat{};
            continue;
        }
        const int c = dir_child[j];
        if (src_of[j] < 0 || c < 0 || src_of[std::size_t(c)] < 0) continue;
        const Vec3 ds = yaw.rotate(rest_wt[std::size_t(src_of[std::size_t(c)])] - rest_wt[std::size_t(src_of[j])]);
        const Vec3 dt = body.joints[std::size_t(c)].world_position - body.joints[j].world_position;
        if (math::length(ds) < 1e-6f || math::length(dt) < 1e-6f) continue;
        // T(t) = D(t) * A^-1 * T0 with A taking ds to dt.
        align_inv[j] = from_to(dt, ds);
    }
    // Frames to sample.
    const double src_fps = 1.0 / bvh.frame_time;
    double fps = options.fps > 0 ? double(options.fps) : src_fps;
    const double duration = double(bvh.frames - 1) * bvh.frame_time;
    // Key times are floats, and the frame count must fit a sane allocation (ADR-1418): a huge
    // Frame Time or fps used to cast an out-of-range double to size_t or ask for terabytes.
    if (!(duration < double(std::numeric_limits<float>::max())) || !std::isfinite(fps)) {
        rep.warning = "motion duration or frame rate out of range";
        return clip;
    }
    const std::size_t limit = std::clamp<std::size_t>((std::size_t{1} << 26) / J, 2, std::size_t{1} << 20);
    const double want = std::floor(duration * fps + 1e-6) + 1;
    std::size_t frames = 0;
    if (want <= double(limit)) {
        frames = std::size_t(want);
    } else { // resample the whole motion at the rate that fits
        frames = limit;
        fps = double(limit - 1) / duration;
        rep.warning += std::string(rep.warning.empty() ? "" : "; ") + std::format("resampled to {} frames ({:.3g} fps)", limit, fps);
    }
    clip.times.resize(frames);
    clip.rotations.resize(frames * J);
    clip.root_translation.resize(frames);
    std::vector<Quat> tw(J);
    const Vec3 rest_root = hips >= 0 ? body.joints[std::size_t(hips)].translation : Vec3{};
    std::vector<Quat> lr2;
    std::vector<Vec3> lt2;
    for (std::size_t f = 0; f < frames; ++f) {
        const double t = double(f) / fps;
        clip.times[f] = float(t);
        // Source local pose, interpolated between file frames.
        const double ff = std::min(t * src_fps, double(bvh.frames - 1));
        const std::uint32_t f0 = std::uint32_t(std::floor(ff));
        const std::uint32_t f1 = std::min(f0 + 1, bvh.frames - 1);
        const float a = float(ff - double(f0));
        evaluate_bvh(bvh, f0, lr, lt);
        if (a > 1e-6f && f1 != f0) {
            evaluate_bvh(bvh, f1, lr2, lt2);
            for (std::size_t s = 0; s < S; ++s) {
                lr[s] = math::slerp(lr[s], lr2[s], a);
                lt[s] = lt[s] + (lt2[s] - lt[s]) * a;
            }
        }
        source_world(bvh, lr, lt, wr, wt);
        for (std::size_t j = 0; j < J; ++j) {
            const Joint& bj = body.joints[j];
            const int p = bj.parent;
            if (src_of[j] < 0) {
                tw[j] = p >= 0 ? math::normalize(tw[std::size_t(p)] * bj.rotation) : bj.world_rotation;
                continue;
            }
            const std::size_t s = std::size_t(src_of[j]);
            const Quat D = math::normalize(yaw * wr[s] * rest_wr[s].conjugate() * yaw.conjugate());
            tw[j] = math::normalize(D * align_inv[j] * bj.world_rotation);
        }
        for (std::size_t j = 0; j < J; ++j) {
            const int p = body.joints[j].parent;
            clip.rotations[f * J + j] = p >= 0 ? math::normalize(tw[std::size_t(p)].conjugate() * tw[j]) : tw[j];
        }
        Vec3 root = rest_root;
        if (hips >= 0 && src_of[std::size_t(hips)] >= 0) {
            const std::size_t s = std::size_t(src_of[std::size_t(hips)]);
            const Vec3 src = yaw.rotate(wt[s]) * (unit * root_scale);
            root = src;
            if (options.in_place) {
                root.x = rest_root.x;
                root.z = rest_root.z;
            }
        }
        clip.root_translation[f] = root;
    }
    // Ground: the lowest foot joint over the clip rests at the body's rest foot height.
    if (options.ground && hips >= 0 && src_of[std::size_t(hips)] >= 0) {
        std::vector<int> feet;
        for (const char* n : {"Foot.L", "Foot.R", "Toe.L", "Toe.R"})
            if (const int j = find_body_joint(body, n); j >= 0) feet.push_back(j);
        float rest_low = 1e9f;
        for (const int j : feet) rest_low = std::min(rest_low, body.joints[std::size_t(j)].world_position.y);
        float clip_low = 1e9f;
        for (std::size_t f = 0; f < frames; ++f) {
            const Pose P = pose_at(body, clip, f);
            for (const int j : feet) clip_low = std::min(clip_low, P.world_position[std::size_t(j)].y);
        }
        if (!feet.empty() && clip_low < 1e8f) {
            const float dy = rest_low - clip_low;
            for (Vec3& r : clip.root_translation) r.y += dy;
        }
    }
    return clip;
}

void add_face(Clip& clip, const FaceTrack& face, float offset_seconds) {
    const std::size_t E = expression_names().size();
    if (face.times.empty() || face.weights.size() != face.times.size() * E) return;
    if (clip.times.empty()) {
        clip.times = face.times;
        clip.face_weights = face.weights;
        return;
    }
    clip.face_weights.assign(clip.times.size() * E, 0.0f);
    std::size_t k = 0;
    for (std::size_t f = 0; f < clip.times.size(); ++f) {
        const float t = clip.times[f] + offset_seconds;
        while (k + 1 < face.times.size() && face.times[k + 1] <= t) ++k;
        std::size_t k1 = std::min(k + 1, face.times.size() - 1);
        float a = 0;
        if (t <= face.times[0]) k1 = k = 0;
        else if (k1 != k) a = std::clamp((t - face.times[k]) / (face.times[k1] - face.times[k]), 0.0f, 1.0f);
        for (std::size_t e = 0; e < E; ++e)
            clip.face_weights[f * E + e] = lerp(face.weights[k * E + e], face.weights[k1 * E + e], a);
    }
}

Pose pose_at(const Body& body, const Clip& clip, std::size_t frame) {
    const std::size_t J = body.joints.size();
    Pose P;
    P.name = clip.name;
    P.rotation.resize(J);
    P.translation.resize(J);
    P.world_position.resize(J);
    const bool joints = clip.rotations.size() == clip.times.size() * J && !clip.times.empty();
    const std::size_t f = clip.times.empty() ? 0 : std::min(frame, clip.times.size() - 1);
    std::vector<Quat> wr(J);
    for (std::size_t j = 0; j < J; ++j) {
        const Joint& bj = body.joints[j];
        P.rotation[j] = joints ? clip.rotations[f * J + j] : bj.rotation;
        P.translation[j] = clip.translations.size() == clip.times.size() * J && !clip.times.empty() ? clip.translations[f * J + j] : bj.translation;
        if (bj.parent < 0 && clip.root_translation.size() == clip.times.size() && !clip.times.empty())
            P.translation[j] = clip.root_translation[f];
        if (bj.parent < 0) {
            // A Pose has no node above the root joint, so the trajectory (ADR-1161) is folded
            // into the root's own rotation and translation.
            if (clip.has_trajectory()) {
                const Quat yaw = Quat::axis_angle({0, 1, 0}, clip.trajectory_yaw[f]);
                P.rotation[j] = math::normalize(yaw * P.rotation[j]);
                P.translation[j] = clip.trajectory[f] + yaw.rotate(P.translation[j]);
            }
            wr[j] = P.rotation[j];
            P.world_position[j] = P.translation[j];
        } else {
            const std::size_t p = std::size_t(bj.parent);
            wr[j] = wr[p] * P.rotation[j];
            P.world_position[j] = P.world_position[p] + wr[p].rotate(P.translation[j]);
        }
    }
    return P;
}

std::vector<float> face_at(const Clip& clip, std::size_t frame) {
    const std::size_t E = expression_names().size();
    std::vector<float> w(E, 0.0f);
    if (clip.times.empty() || clip.face_weights.size() != clip.times.size() * E) return w;
    const std::size_t f = std::min(frame, clip.times.size() - 1);
    std::copy_n(clip.face_weights.begin() + std::ptrdiff_t(f * E), E, w.begin());
    return w;
}

} // namespace gamut::anatomy::capture
