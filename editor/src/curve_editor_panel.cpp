// SPDX-License-Identifier: Apache-2.0
// Curve Editor (ADR-1159): `.vcurve` curve assets (ADR-1158) as a graph. Every channel is drawn
// over the visible time range (dimmed outside its keys, where pre/post wrapping applies); keys
// of the active channel are dragged, double-clicking adds one on the curve, the selected key's
// tangent handles set its slopes (Alt breaks them), and a key panel below edits exact numbers,
// segment and tangent modes. Presets, channels and wrap modes sit in the toolbar, edits have
// their own undo, and saving writes the JSON a running game reloads on its next curve.* call.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/ui/style.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <iterator>
#include <limits>

namespace gamut::editor {

namespace tk = ui::tokens;
namespace sfs = std::filesystem;
using gameplay::Curve;
using gameplay::CurveChannel;
using gameplay::CurveInterp;
using gameplay::CurveKey;
using gameplay::CurveTangent;
using gameplay::CurveWrap;

namespace {

constexpr std::size_t kUndoLimit = 200;
constexpr float kSameTime = 1e-6f;
constexpr float kPad = 12.0f;
constexpr float kHandlePx = 44.0f;
// One label per gameplay::CurveInterp, in its order: the three plain segments, then ten easing
// families of In, Out and In Out (ADR-1391), then the CSS steps() and cubic-bezier() segments (ADR-1417),
// then CSS linear() points and the damped spring (ADR-1440).
constexpr const char* kInterpLabels[] = {
    "Constant",          "Linear",            "Cubic",
    "Ease In Sine",      "Ease Out Sine",     "Ease In Out Sine",
    "Ease In Quad",      "Ease Out Quad",     "Ease In Out Quad",
    "Ease In Cubic",     "Ease Out Cubic",    "Ease In Out Cubic",
    "Ease In Quart",     "Ease Out Quart",    "Ease In Out Quart",
    "Ease In Quint",     "Ease Out Quint",    "Ease In Out Quint",
    "Ease In Expo",      "Ease Out Expo",     "Ease In Out Expo",
    "Ease In Circ",      "Ease Out Circ",     "Ease In Out Circ",
    "Ease In Back",      "Ease Out Back",     "Ease In Out Back",
    "Ease In Elastic",   "Ease Out Elastic",  "Ease In Out Elastic",
    "Ease In Bounce",    "Ease Out Bounce",   "Ease In Out Bounce",
    "Steps",             "Cubic Bezier",
    "Points (CSS linear)", "Spring",
};
static_assert(std::size(kInterpLabels) == gameplay::kCurveInterpCount, "a label for every curve segment mode");
constexpr int kInterpLabelCount = static_cast<int>(std::size(kInterpLabels));
constexpr const char* kEaseFamilies[] = {"Sine", "Quad", "Cubic", "Quart", "Quint", "Expo", "Circ", "Back", "Elastic", "Bounce"};
constexpr const char* kTangentLabels[] = {"Auto", "Flat", "User", "Broken"};
constexpr const char* kWrapLabels[] = {"Clamp", "Loop", "Ping-pong", "Offset"};
constexpr const char* kJumpLabels[] = {"End", "Start", "None", "Both"};
// CSS's named cubic-bezier timing functions, offered as starting points (ADR-1417).
struct BezierPreset {
    const char* name;
    std::array<float, 4> p;
};
constexpr BezierPreset kBezierPresets[] = {
    {"ease", {0.25f, 0.1f, 0.25f, 1.0f}},
    {"ease-in", {0.42f, 0.0f, 1.0f, 1.0f}},
    {"ease-out", {0.0f, 0.0f, 0.58f, 1.0f}},
    {"ease-in-out", {0.42f, 0.0f, 0.58f, 1.0f}},
};
// CSS linear() timings designers paste from easing generators (ADR-1440), as starting points.
struct LinearPreset {
    const char* name;
    const char* css;
};
constexpr LinearPreset kLinearPresets[] = {
    {"linear", "0, 1"},
    {"bounce", "0, 0.063, 0.25, 0.563, 1 36.4%, 0.812, 0.75, 0.813, 1 72.7%, 0.953, 0.938, 0.953, 1 90.9%, 0.984, 1 100%"},
    {"spring", "0, 0.009, 0.035 2.1%, 0.141 4.4%, 0.723 12.9%, 0.938 16.7%, 1.017, 1.077, 1.121, 1.149 24.3%, 1.159, 1.163, 1.161, "
               "1.154 29.9%, 1.129 32.8%, 1.051 39.6%, 1.017 43.1%, 0.991, 0.977 51%, 0.974 53.8%, 0.975 57.1%, 0.997 69.8%, 1.003 76.9%, 1"},
    {"hold then rise", "0, 0 50%, 1"},
};
constexpr const char* kPresetLabels[] = {"Linear", "Ease In", "Ease Out", "Ease In-Out", "Bell", "Step"};
constexpr ImU32 kChannelColors[] = {IM_COL32(90, 210, 210, 255), IM_COL32(235, 95, 90, 255), IM_COL32(120, 210, 95, 255),
                                    IM_COL32(95, 140, 240, 255), IM_COL32(230, 190, 80, 255), IM_COL32(200, 120, 230, 255)};

ImU32 channel_color(const Curve& c, std::size_t i) {
    // r/g/b/a and x/y/z channels take their usual colours; others cycle.
    const std::string& n = c.channels[i].name;
    if (n == "r" || n == "x") return kChannelColors[1];
    if (n == "g" || n == "y") return kChannelColors[2];
    if (n == "b" || n == "z") return kChannelColors[3];
    if (n == "a" || n == "w") return IM_COL32(200, 200, 200, 255);
    return kChannelColors[i % std::size(kChannelColors)];
}

float nice_step(float target) {
    if (!(target > 0) || !std::isfinite(target)) return 1.0f;
    const float p = std::pow(10.0f, std::floor(std::log10(target)));
    for (float m : {1.0f, 2.0f, 5.0f})
        if (m * p >= target) return m * p;
    return 10.0f * p;
}

std::string fresh_channel(const Curve& c, std::string_view base) {
    std::string name(base);
    for (int i = 2; c.channel(name) != Curve::npos; ++i) name = std::format("{}_{}", base, i);
    return name;
}

// Sorted, unique, in-range key indices.
std::vector<std::size_t> clean_keys(std::vector<std::size_t> keys, std::size_t count) {
    std::erase_if(keys, [&](std::size_t k) { return k >= count; });
    std::ranges::sort(keys);
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

// How far (in time) a group of selected keys can move before one meets an unselected neighbour.
std::pair<float, float> group_time_range(const std::vector<CurveKey>& keys, const std::vector<std::size_t>& sel, float gap) {
    float lo = -std::numeric_limits<float>::infinity(), hi = std::numeric_limits<float>::infinity();
    for (std::size_t i : sel) {
        if (i > 0 && !std::ranges::binary_search(sel, i - 1)) lo = std::max(lo, keys[i - 1].time + gap - keys[i].time);
        if (i + 1 < keys.size() && !std::ranges::binary_search(sel, i + 1)) hi = std::min(hi, keys[i + 1].time - gap - keys[i].time);
    }
    return {lo, hi};
}

float snap_to(float v, float step) { return step > 0 ? std::round(v / step) * step : v; }

// System clipboard form of copied keys (ADR-1222): a one-channel curve in the .vcurve format,
// tagged so ordinary text is never taken for keys. Another Studio window pastes it.
std::string curve_clip_text(const std::vector<CurveKey>& keys) {
    Curve c;
    CurveChannel ch;
    ch.keys = keys;
    c.channels.push_back(std::move(ch));
    auto body = json::parse(gameplay::write_curve(c));
    if (!body.ok()) return {};
    json::Value doc = json::Value::object();
    doc.set("gamut_curve_keys", json::Value(1.0));
    doc.set("curve", std::move(*body));
    return json::stringify(doc, false);
}

std::optional<std::vector<CurveKey>> curve_clip_keys(std::string_view text) {
    if (text.find("gamut_curve_keys") == std::string_view::npos) return std::nullopt;
    auto doc = json::parse(text);
    if (!doc.ok() || !doc->is_object()) return std::nullopt;
    const json::Value* tag = doc->find("gamut_curve_keys");
    const json::Value* body = doc->find("curve");
    if (!tag || tag->as_int() != 1 || !body) return std::nullopt;
    auto c = gameplay::parse_curve(json::stringify(*body, false), "clipboard");
    if (!c.ok() || c->channels.empty() || c->channels.front().keys.empty()) return std::nullopt;
    if (c->channels.front().keys.size() > gameplay::kMaxCurveKeys) return std::nullopt;
    return c->channels.front().keys;
}

std::vector<CurveKey> preset_keys(Editor::CurvePreset p) {
    using P = Editor::CurvePreset;
    switch (p) {
    case P::Linear: return {CurveKey{0, 0, CurveInterp::Linear}, CurveKey{1, 1, CurveInterp::Linear}};
    case P::EaseIn: return {CurveKey{0, 0, CurveInterp::Cubic, CurveTangent::User, 0, 0}, CurveKey{1, 1, CurveInterp::Cubic, CurveTangent::User, 2, 2}};
    case P::EaseOut: return {CurveKey{0, 0, CurveInterp::Cubic, CurveTangent::User, 2, 2}, CurveKey{1, 1, CurveInterp::Cubic, CurveTangent::User, 0, 0}};
    case P::EaseInOut: return {CurveKey{0, 0}, CurveKey{1, 1}};
    case P::Bell: return {CurveKey{0, 0}, CurveKey{0.5f, 1}, CurveKey{1, 0}};
    case P::Step: return {CurveKey{0, 0, CurveInterp::Constant}, CurveKey{1, 1, CurveInterp::Constant}};
    }
    return {};
}

} // namespace

// ---- document ------------------------------------------------------------------------------

Status Editor::open_curve(std::string_view path) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    const assets::AssetRecord* rec = db_->find_path(path);
    if (!rec || rec->kind != assets::AssetKind::Curve) return make_error(ErrorCode::NotFound, std::format("{} is not a curve in the project", path));
    if (cv_curve_ && cv_dirty_ && cv_path_ != rec->path)
        return make_error(ErrorCode::InvalidArgument, std::format("{} has unsaved changes; save or revert it first", cv_path_));
    cv_path_ = rec->path;
    cv_curve_.reset();
    cv_error_.clear();
    cv_undo_.clear();
    cv_redo_.clear();
    cv_dirty_ = false;
    cv_channel_ = 0;
    cv_key_.reset(), cv_sel_.clear();
    cv_drag_.reset();
    cv_hidden_ = 0;
    cv_frame_ = true;
    show_curve_editor_ = true;
    show_panel(Panel::CurveEditor);
    auto text = fs::read_text(db_->source_path(*rec));
    if (!text) {
        cv_error_ = text.error().message;
        return make_error(text.error().code, std::format("{}: {}", rec->path, cv_error_));
    }
    auto c = gameplay::parse_curve(*text, rec->path);
    if (!c) {
        cv_error_ = c.error().message;
        return make_error(ErrorCode::InvalidArgument, cv_error_);
    }
    cv_curve_ = std::move(*c);
    return {};
}

Result<Uuid> Editor::create_curve(std::string_view relative_path) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    std::string rel(relative_path);
    if (rel.empty()) {
        rel = "curves/Curve.vcurve";
        for (int i = 2; sfs::exists(db_->assets_dir() / rel); ++i) rel = std::format("curves/Curve_{}.vcurve", i);
    } else if (!rel.ends_with(gameplay::kCurveExtension)) {
        rel += gameplay::kCurveExtension;
    }
    auto clean = fs::sanitize_relative(rel);
    if (!clean) return std::move(clean).error();
    const sfs::path file = db_->assets_dir() / *clean;
    if (sfs::exists(file)) return make_error(ErrorCode::AlreadyExists, *clean + " already exists");
    std::error_code ec;
    sfs::create_directories(file.parent_path(), ec);
    GAMUT_TRY_STATUS(fs::write_text_atomic(file, gameplay::write_curve(gameplay::default_curve())));
    (void)db_->refresh();
    const assets::AssetRecord* rec = db_->find_path(*clean);
    if (!rec) return make_error(ErrorCode::IoError, "curve was written but not registered: " + *clean);
    notify("Created curve " + *clean);
    if (!cv_dirty_) GAMUT_TRY_STATUS(open_curve(rec->path));
    return rec->uuid;
}

Status Editor::save_curve() {
    if (!db_ || !cv_curve_) return make_error(ErrorCode::InvalidArgument, "no curve is open");
    if (const auto problems = cv_curve_->problems(); !problems.empty())
        return make_error(ErrorCode::InvalidArgument, std::format("{} not saved: {}", cv_path_, problems.front()));
    const assets::AssetRecord* rec = db_->find_path(cv_path_);
    if (!rec) return make_error(ErrorCode::NotFound, cv_path_ + " is no longer in the project");
    GAMUT_TRY_STATUS(fs::write_text_atomic(db_->source_path(*rec), gameplay::write_curve(*cv_curve_)));
    cv_dirty_ = false;
    notify("Saved " + cv_path_);
    return {};
}

void Editor::revert_curve() {
    if (cv_path_.empty()) return;
    cv_dirty_ = false;
    const std::string path = cv_path_;
    (void)open_curve(path);
}

void Editor::cv_checkpoint() {
    if (!cv_curve_) return;
    cv_undo_.push_back(*cv_curve_);
    if (cv_undo_.size() > kUndoLimit) cv_undo_.erase(cv_undo_.begin());
    cv_redo_.clear();
    cv_dirty_ = true;
}

bool Editor::undo_curve() {
    if (!cv_curve_ || cv_undo_.empty()) return false;
    cv_redo_.push_back(std::move(*cv_curve_));
    cv_curve_ = std::move(cv_undo_.back());
    cv_undo_.pop_back();
    cv_dirty_ = true;
    cv_key_.reset(), cv_sel_.clear();
    cv_channel_ = std::min(cv_channel_, cv_curve_->channels.size() - 1);
    return true;
}

bool Editor::redo_curve() {
    if (!cv_curve_ || cv_redo_.empty()) return false;
    cv_undo_.push_back(std::move(*cv_curve_));
    cv_curve_ = std::move(cv_redo_.back());
    cv_redo_.pop_back();
    cv_dirty_ = true;
    cv_key_.reset(), cv_sel_.clear();
    cv_channel_ = std::min(cv_channel_, cv_curve_->channels.size() - 1);
    return true;
}

void Editor::set_curve_active_channel(std::size_t channel) noexcept {
    if (!cv_curve_ || channel >= cv_curve_->channels.size() || channel == cv_channel_) return;
    cv_channel_ = channel;
    cv_key_.reset(), cv_sel_.clear();
    if (channel < 32) cv_hidden_ &= ~(1u << channel);
}

std::optional<std::size_t> Editor::curve_add_key(std::size_t channel, float time, std::optional<float> value) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size() || !std::isfinite(time)) return std::nullopt;
    CurveChannel& ch = cv_curve_->channels[channel];
    if (ch.keys.size() >= gameplay::kMaxCurveKeys) return std::nullopt;
    cv_checkpoint();
    CurveKey k;
    k.time = time;
    k.value = value.value_or(ch.evaluate(time));
    const std::size_t i = ch.insert(k);
    if (channel == cv_channel_) cv_key_ = i, cv_sel_ = {i};
    return i;
}

Result<std::size_t> Editor::curve_set_key(std::size_t channel, std::size_t index, const CurveKey& key) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size() || index >= cv_curve_->channels[channel].keys.size())
        return make_error(ErrorCode::InvalidArgument, "no such key");
    if (!std::isfinite(key.time) || !std::isfinite(key.value) || !std::isfinite(key.in_slope) || !std::isfinite(key.out_slope))
        return make_error(ErrorCode::InvalidArgument, "key numbers must be finite");
    if (!(key.in_weight > 0 && key.in_weight <= 1) || !(key.out_weight > 0 && key.out_weight <= 1))
        return make_error(ErrorCode::InvalidArgument, "handle weights must be above 0 and at most 1");
    CurveChannel& ch = cv_curve_->channels[channel];
    for (std::size_t i = 0; i < ch.keys.size(); ++i)
        if (i != index && std::abs(ch.keys[i].time - key.time) <= kSameTime)
            return make_error(ErrorCode::InvalidArgument, std::format("another key is at time {:g}", key.time));
    if (ch.keys[index] == key) return index;
    cv_checkpoint();
    ch.keys.erase(ch.keys.begin() + static_cast<std::ptrdiff_t>(index));
    const std::size_t at = ch.insert(key);
    if (channel == cv_channel_) cv_key_ = at, cv_sel_ = {at};
    return at;
}

Status Editor::curve_remove_key(std::size_t channel, std::size_t index) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size() || index >= cv_curve_->channels[channel].keys.size())
        return make_error(ErrorCode::InvalidArgument, "no such key");
    cv_checkpoint();
    auto& keys = cv_curve_->channels[channel].keys;
    keys.erase(keys.begin() + static_cast<std::ptrdiff_t>(index));
    if (channel == cv_channel_) cv_key_.reset(), cv_sel_.clear();
    return {};
}

Status Editor::curve_set_wrap(std::size_t channel, CurveWrap pre, CurveWrap post) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size()) return make_error(ErrorCode::InvalidArgument, "no such channel");
    CurveChannel& ch = cv_curve_->channels[channel];
    if (ch.pre == pre && ch.post == post) return {};
    cv_checkpoint();
    ch.pre = pre;
    ch.post = post;
    return {};
}

Result<std::size_t> Editor::curve_add_channel(std::string name) {
    if (!cv_curve_) return make_error(ErrorCode::InvalidArgument, "no curve is open");
    if (cv_curve_->channels.size() >= gameplay::kMaxCurveChannels)
        return make_error(ErrorCode::InvalidArgument, std::format("a curve has at most {} channels", gameplay::kMaxCurveChannels));
    if (name.empty()) name = fresh_channel(*cv_curve_, "value");
    if (!gameplay::is_curve_channel_name(name))
        return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not a channel name (a letter or _, then letters, digits or _)", name));
    if (cv_curve_->channel(name) != Curve::npos) return make_error(ErrorCode::AlreadyExists, std::format("there is already a channel '{}'", name));
    cv_checkpoint();
    CurveChannel ch;
    if (!cv_curve_->channels.empty()) ch = cv_curve_->channels.front();
    else ch.keys = gameplay::default_curve().channels.front().keys;
    ch.name = std::move(name);
    cv_curve_->channels.push_back(std::move(ch));
    set_curve_active_channel(cv_curve_->channels.size() - 1);
    return cv_curve_->channels.size() - 1;
}

Status Editor::curve_remove_channel(std::size_t channel) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size()) return make_error(ErrorCode::InvalidArgument, "no such channel");
    if (cv_curve_->channels.size() == 1) return make_error(ErrorCode::InvalidArgument, "a curve keeps at least one channel");
    cv_checkpoint();
    cv_curve_->channels.erase(cv_curve_->channels.begin() + static_cast<std::ptrdiff_t>(channel));
    cv_channel_ = std::min(cv_channel_, cv_curve_->channels.size() - 1);
    cv_key_.reset(), cv_sel_.clear();
    return {};
}

Status Editor::curve_rename_channel(std::size_t channel, std::string name) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size()) return make_error(ErrorCode::InvalidArgument, "no such channel");
    if (cv_curve_->channels[channel].name == name) return {};
    if (!gameplay::is_curve_channel_name(name))
        return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not a channel name (a letter or _, then letters, digits or _)", name));
    if (cv_curve_->channel(name) != Curve::npos) return make_error(ErrorCode::AlreadyExists, std::format("there is already a channel '{}'", name));
    cv_checkpoint();
    cv_curve_->channels[channel].name = std::move(name);
    return {};
}

Status Editor::curve_apply_preset(std::size_t channel, CurvePreset preset) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size()) return make_error(ErrorCode::InvalidArgument, "no such channel");
    cv_checkpoint();
    cv_curve_->channels[channel].keys = preset_keys(preset);
    if (channel == cv_channel_) cv_key_.reset(), cv_sel_.clear();
    cv_frame_ = true;
    return {};
}

void Editor::curve_select_keys(std::vector<std::size_t> keys) {
    cv_sel_.clear();
    if (!cv_curve_) return cv_key_.reset();
    cv_channel_ = std::min(cv_channel_, cv_curve_->channels.size() - 1);
    keys = clean_keys(std::move(keys), cv_curve_->channels[cv_channel_].keys.size());
    if (keys.empty()) return cv_key_.reset();
    if (!cv_key_ || !std::ranges::binary_search(keys, *cv_key_)) cv_key_ = keys.front();
    cv_sel_ = std::move(keys);
}

Status Editor::curve_move_keys(std::size_t channel, const std::vector<std::size_t>& keys, float dt, float dv) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size()) return make_error(ErrorCode::InvalidArgument, "no such channel");
    CurveChannel& ch = cv_curve_->channels[channel];
    const std::vector<std::size_t> sel = clean_keys(keys, ch.keys.size());
    if (sel.empty()) return make_error(ErrorCode::InvalidArgument, "no keys to move");
    if (!std::isfinite(dt) || !std::isfinite(dv)) return make_error(ErrorCode::InvalidArgument, "the offset must be finite");
    const auto [lo, hi] = group_time_range(ch.keys, sel, 2 * kSameTime);
    if (dt < lo || dt > hi) return make_error(ErrorCode::InvalidArgument, "the keys would pass another key");
    for (std::size_t i : sel)
        if (!std::isfinite(ch.keys[i].time + dt) || !std::isfinite(ch.keys[i].value + dv))
            return make_error(ErrorCode::InvalidArgument, "the moved keys would not be finite");
    if (dt == 0 && dv == 0) return {};
    cv_checkpoint();
    for (std::size_t i : sel) ch.keys[i].time += dt, ch.keys[i].value += dv;
    return {};
}

void Editor::set_curve_snap_step(float time, float value) noexcept {
    cv_snap_time_ = std::isfinite(time) && time > 0 ? time : 0.0f;
    cv_snap_value_ = std::isfinite(value) && value > 0 ? value : 0.0f;
}

Status Editor::curve_set_key_css_linear(std::size_t channel, std::size_t index, std::string_view css) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size()) return make_error(ErrorCode::InvalidArgument, "no such channel");
    if (index >= cv_curve_->channels[channel].keys.size()) return make_error(ErrorCode::InvalidArgument, "no such key");
    auto pts = gameplay::parse_css_linear(css);
    if (!pts) return make_error(ErrorCode::InvalidArgument, std::format("linear(): {}", pts.error().message));
    CurveKey k = cv_curve_->channels[channel].keys[index];
    k.interp = CurveInterp::Points;
    k.points = std::move(*pts);
    if (auto r = curve_set_key(channel, index, k); !r) return std::move(r).error();
    return {};
}

Status Editor::curve_set_keys_interp(std::size_t channel, const std::vector<std::size_t>& keys, CurveInterp interp) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size()) return make_error(ErrorCode::InvalidArgument, "no such channel");
    if (static_cast<std::size_t>(interp) >= gameplay::kCurveInterpCount) return make_error(ErrorCode::InvalidArgument, "unknown segment mode");
    CurveChannel& ch = cv_curve_->channels[channel];
    const std::vector<std::size_t> sel = clean_keys(keys, ch.keys.size());
    if (sel.empty()) return make_error(ErrorCode::InvalidArgument, "no keys to change");
    if (std::ranges::all_of(sel, [&](std::size_t i) { return ch.keys[i].interp == interp; })) return {};
    cv_checkpoint();
    for (std::size_t i : sel) ch.keys[i].interp = interp;
    return {};
}

Status Editor::curve_set_keys_tangent(std::size_t channel, const std::vector<std::size_t>& keys, CurveTangent tangent) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size()) return make_error(ErrorCode::InvalidArgument, "no such channel");
    if (static_cast<unsigned>(tangent) > static_cast<unsigned>(CurveTangent::Broken)) return make_error(ErrorCode::InvalidArgument, "unknown tangent mode");
    CurveChannel& ch = cv_curve_->channels[channel];
    const std::vector<std::size_t> sel = clean_keys(keys, ch.keys.size());
    if (sel.empty()) return make_error(ErrorCode::InvalidArgument, "no keys to change");
    if (std::ranges::all_of(sel, [&](std::size_t i) { return ch.keys[i].tangent == tangent; })) return {};
    cv_checkpoint();
    // Slopes come from the curve before any key changes, so the order of the loop does not matter.
    std::vector<gameplay::CurveSlopes> slopes;
    for (std::size_t i : sel) slopes.push_back(ch.slopes(i));
    for (std::size_t n = 0; n < sel.size(); ++n) {
        CurveKey& k = ch.keys[sel[n]];
        k.tangent = tangent;
        k.in_slope = slopes[n].in;
        k.out_slope = tangent == CurveTangent::User ? 0.5f * (slopes[n].in + slopes[n].out) : slopes[n].out;
    }
    return {};
}

Status Editor::curve_set_keys_slopes(std::size_t channel, const std::vector<std::size_t>& keys, std::optional<float> in, std::optional<float> out,
                                     bool merge) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size()) return make_error(ErrorCode::InvalidArgument, "no such channel");
    if ((in && !std::isfinite(*in)) || (out && !std::isfinite(*out))) return make_error(ErrorCode::InvalidArgument, "slopes must be finite numbers");
    if (!in && !out) return {};
    CurveChannel& ch = cv_curve_->channels[channel];
    const std::vector<std::size_t> sel = clean_keys(keys, ch.keys.size());
    if (sel.empty()) return make_error(ErrorCode::InvalidArgument, "no keys to change");
    // Slopes come from the curve before any key changes (Auto slopes depend on the neighbours).
    std::vector<gameplay::CurveSlopes> slopes;
    for (std::size_t i : sel) slopes.push_back(ch.slopes(i));
    bool any = false;
    for (std::size_t n = 0; n < sel.size(); ++n) {
        const CurveKey& k = ch.keys[sel[n]];
        const float ni = in.value_or(slopes[n].in), no = out.value_or(slopes[n].out);
        const CurveTangent nt = k.tangent == CurveTangent::User && ni == no ? CurveTangent::User : CurveTangent::Broken;
        any |= k.tangent != nt || k.in_slope != ni || k.out_slope != no;
    }
    if (!any) return {};
    if (!merge || !cv_field_edit_) cv_checkpoint();
    if (merge) cv_field_edit_ = true;
    for (std::size_t n = 0; n < sel.size(); ++n) {
        CurveKey& k = ch.keys[sel[n]];
        const float ni = in.value_or(slopes[n].in), no = out.value_or(slopes[n].out);
        k.tangent = k.tangent == CurveTangent::User && ni == no ? CurveTangent::User : CurveTangent::Broken;
        k.in_slope = ni;
        k.out_slope = no;
    }
    return {};
}

Status Editor::curve_set_keys_weights(std::size_t channel, const std::vector<std::size_t>& keys, std::optional<float> in,
                                      std::optional<float> out, bool merge) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size()) return make_error(ErrorCode::InvalidArgument, "no such channel");
    if ((in && !std::isfinite(*in)) || (out && !std::isfinite(*out))) return make_error(ErrorCode::InvalidArgument, "weights must be finite numbers");
    CurveChannel& ch = cv_curve_->channels[channel];
    const std::vector<std::size_t> sel = clean_keys(keys, ch.keys.size());
    if (sel.empty()) return make_error(ErrorCode::InvalidArgument, "no keys to change");
    CurveChannel probe = ch;
    if (gameplay::set_curve_key_weights(probe, sel, in, out) == 0) return {};
    if (!merge || !cv_field_edit_) cv_checkpoint();
    if (merge) cv_field_edit_ = true;
    ch = std::move(probe);
    return {};
}

Status Editor::curve_remove_keys(std::size_t channel, const std::vector<std::size_t>& keys) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size()) return make_error(ErrorCode::InvalidArgument, "no such channel");
    auto& list = cv_curve_->channels[channel].keys;
    const std::vector<std::size_t> sel = clean_keys(keys, list.size());
    if (sel.empty()) return make_error(ErrorCode::InvalidArgument, "no keys to delete");
    cv_checkpoint();
    for (auto it = sel.rbegin(); it != sel.rend(); ++it) list.erase(list.begin() + static_cast<std::ptrdiff_t>(*it));
    if (channel == cv_channel_) cv_key_.reset(), cv_sel_.clear();
    return {};
}

std::size_t Editor::curve_copy_keys() {
    if (!cv_curve_) return 0;
    const auto& list = cv_curve_->channels[std::min(cv_channel_, cv_curve_->channels.size() - 1)].keys;
    // The selection, or else the current key. Built without copy-then-push_back, which GCC 15
    // at -O2 (RelWithDebInfo release builds) misreports as -Wfree-nonheap-object.
    std::vector<std::size_t> sel;
    if (!cv_sel_.empty()) sel = cv_sel_;
    else if (cv_key_) sel.assign(1, *cv_key_);
    sel = clean_keys(std::move(sel), list.size());
    if (sel.empty()) return 0;
    cv_clip_.clear();
    for (std::size_t i : sel) {
        CurveKey k = list[i];
        k.time -= list[sel.front()].time;
        cv_clip_.push_back(k);
    }
    if (ImGui::GetCurrentContext())
        if (const std::string text = curve_clip_text(cv_clip_); !text.empty()) ImGui::SetClipboardText(text.c_str());
    return cv_clip_.size();
}

Result<std::vector<std::size_t>> Editor::curve_paste_keys(std::size_t channel, float time) {
    if (!cv_curve_ || channel >= cv_curve_->channels.size()) return make_error(ErrorCode::InvalidArgument, "no such channel");
    // Keys copied in another Studio window arrive through the system clipboard; other text there
    // leaves the keys copied here as they are.
    if (ImGui::GetCurrentContext())
        if (const char* sys = ImGui::GetClipboardText(); sys && *sys)
            if (auto keys = curve_clip_keys(sys)) cv_clip_ = std::move(*keys);
    if (cv_clip_.empty()) return make_error(ErrorCode::InvalidArgument, "no keys have been copied");
    if (!std::isfinite(time)) return make_error(ErrorCode::InvalidArgument, "the paste time must be finite");
    std::vector<CurveKey> pasted = cv_clip_;
    for (CurveKey& k : pasted) {
        k.time += time;
        if (!std::isfinite(k.time)) return make_error(ErrorCode::InvalidArgument, "the pasted keys would not be finite");
    }
    CurveChannel next = cv_curve_->channels[channel];
    std::erase_if(next.keys, [&](const CurveKey& k) {
        return std::ranges::any_of(pasted, [&](const CurveKey& p) { return std::abs(p.time - k.time) <= kSameTime; });
    });
    if (next.keys.size() + pasted.size() > gameplay::kMaxCurveKeys)
        return make_error(ErrorCode::InvalidArgument, std::format("a channel has at most {} keys", gameplay::kMaxCurveKeys));
    for (const CurveKey& k : pasted) (void)next.insert(k);
    std::vector<std::size_t> at;
    for (std::size_t i = 0; i < next.keys.size(); ++i)
        if (std::ranges::any_of(pasted, [&](const CurveKey& p) { return p.time == next.keys[i].time; })) at.push_back(i);
    cv_checkpoint();
    cv_curve_->channels[channel] = std::move(next);
    if (channel == cv_channel_) {
        cv_key_.reset();
        curve_select_keys(at);
    }
    return at;
}

// ---- panel ---------------------------------------------------------------------------------

void Editor::draw_curve_editor() {
    curve_focused_ = false;
    if (!show_curve_editor_) return;
    ImGui::SetNextWindowSize(ImVec2(820, 520), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::CurveEditor), &show_curve_editor_)) {
        ImGui::End();
        return;
    }
    curve_focused_ = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (!db_) {
        ImGui::TextColored(tk::kTextMuted, "Open a project to edit its curves.");
        ImGui::End();
        return;
    }
    if (cv_path_.empty()) {
        ImGui::TextWrapped("Curves map one number to another: damage over distance, XP per level, a shake over time. "
                           "Scripts sample them with curve.eval. Double-click a .vcurve in Assets, or create one.");
        if (ImGui::Button("New Curve"))
            if (auto id = create_curve(); !id) notify(id.error().message, true);
        ImGui::End();
        return;
    }

    // Toolbar: file, history.
    ImGui::TextUnformatted(cv_path_.c_str());
    if (cv_dirty_) {
        ImGui::SameLine();
        ImGui::TextColored(tk::kWarning, "(unsaved)");
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!cv_curve_ || !cv_dirty_);
    if (ImGui::SmallButton("Save"))
        if (auto st = save_curve(); !st) notify(st.error().message, true);
    ImGui::EndDisabled();
    kit::tooltip("Write the curve (Ctrl+S while this window is focused)");
    ImGui::SameLine();
    ImGui::BeginDisabled(!cv_dirty_);
    if (ImGui::SmallButton("Revert")) revert_curve();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(cv_undo_.empty());
    if (ImGui::SmallButton("Undo")) (void)undo_curve();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(cv_redo_.empty());
    if (ImGui::SmallButton("Redo")) (void)redo_curve();
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::SmallButton("Edit as Text"))
        if (auto st = edit_in_studio(cv_path_); !st) notify(st.error().message, true);
    kit::tooltip("Open the JSON in the Script Editor");

    if (!cv_curve_) {
        ImGui::Separator();
        ImGui::TextColored(tk::kDanger, "This curve does not load:");
        ImGui::TextWrapped("%s", cv_error_.c_str());
        if (ImGui::Button("Reload")) revert_curve();
        ImGui::End();
        return;
    }
    Curve& c = *cv_curve_;
    cv_channel_ = std::min(cv_channel_, c.channels.size() - 1);
    if (cv_key_ && *cv_key_ >= c.channels[cv_channel_].keys.size()) cv_key_.reset(), cv_sel_.clear();
    cv_sel_ = clean_keys(std::move(cv_sel_), c.channels[cv_channel_].keys.size());
    if (!cv_key_) cv_sel_.clear();
    else if (!std::ranges::binary_search(cv_sel_, *cv_key_)) cv_sel_ = {*cv_key_};

    const ImGuiIO& io = ImGui::GetIO();
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !io.WantTextInput) {
        const bool ctrl = io.KeyCtrl || io.KeySuper;
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_S) && cv_dirty_)
            if (auto st = save_curve(); !st) notify(st.error().message, true);
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Z)) (void)(io.KeyShift ? redo_curve() : undo_curve());
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Y)) (void)redo_curve();
        if (cv_key_ && (ImGui::IsKeyPressed(ImGuiKey_Delete) || ImGui::IsKeyPressed(ImGuiKey_Backspace)))
            (void)curve_remove_keys(cv_channel_, cv_sel_);
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_A)) {
            std::vector<std::size_t> all(c.channels[cv_channel_].keys.size());
            for (std::size_t i = 0; i < all.size(); ++i) all[i] = i;
            curve_select_keys(std::move(all));
        }
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_C))
            if (const std::size_t n = curve_copy_keys()) notify(std::format("Copied {} key{}", n, n == 1 ? "" : "s"));
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_V))
            if (auto r = curve_paste_keys(cv_channel_, cv_hover_t_.value_or(cv_probe_)); !r && !cv_clip_.empty()) notify(r.error().message, true);
        if (ImGui::IsKeyPressed(ImGuiKey_F)) cv_frame_ = true;
    }

    // Channels: visibility toggles, the active one, add/rename/remove.
    for (std::size_t i = 0; i < c.channels.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        bool on = i >= 32 || (cv_hidden_ & (1u << i)) == 0;
        ImGui::PushStyleColor(ImGuiCol_CheckMark, channel_color(c, i));
        if (ImGui::Checkbox("##vis", &on) && i < 32) cv_hidden_ ^= 1u << i;
        ImGui::PopStyleColor();
        kit::tooltip("Show or hide this channel");
        ImGui::SameLine(0, 2);
        if (ImGui::Selectable(c.channels[i].name.c_str(), i == cv_channel_, 0, ImVec2(ImGui::CalcTextSize(c.channels[i].name.c_str()).x, 0)))
            set_curve_active_channel(i);
        if (ImGui::BeginPopupContextItem("##chan")) {
            ImGui::SetNextItemWidth(140);
            std::string name = c.channels[i].name;
            if (ImGui::InputText("Name", &name, ImGuiInputTextFlags_EnterReturnsTrue))
                if (auto st = curve_rename_channel(i, name); !st) notify(st.error().message, true);
            if (ImGui::MenuItem("Remove Channel", nullptr, false, c.channels.size() > 1))
                if (auto st = curve_remove_channel(i); !st) notify(st.error().message, true);
            ImGui::EndPopup();
        }
        kit::tooltip("Click to edit this channel; right-click to rename or remove it");
        ImGui::SameLine();
        ImGui::PopID();
        if (i >= c.channels.size()) break; // removed from the context menu
    }
    if (ImGui::SmallButton("+ Channel")) ImGui::OpenPopup("##cv_new_channel");
    if (ImGui::BeginPopup("##cv_new_channel")) {
        ImGui::SetNextItemWidth(140);
        const bool enter = ImGui::InputTextWithHint("##name", "name (r, g, b, a ...)", &cv_new_channel_, ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if (ImGui::Button("Add") || enter) {
            if (auto r = curve_add_channel(cv_new_channel_); !r) notify(r.error().message, true);
            cv_new_channel_.clear();
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::MenuItem("RGBA colour channels", nullptr, false, c.channels.size() + 4 <= gameplay::kMaxCurveChannels)) {
            for (const char* n : {"r", "g", "b", "a"})
                if (c.channel(n) == Curve::npos) (void)curve_add_channel(n);
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Preset")) ImGui::OpenPopup("##cv_preset");
    kit::tooltip("Replace the active channel with a ready-made shape from (0, 0) to (1, 1)");
    if (ImGui::BeginPopup("##cv_preset")) {
        for (int p = 0; p < static_cast<int>(std::size(kPresetLabels)); ++p)
            if (ImGui::MenuItem(kPresetLabels[p])) (void)curve_apply_preset(cv_channel_, static_cast<CurvePreset>(p));
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    {
        CurveChannel& ch = c.channels[cv_channel_];
        int pre = static_cast<int>(ch.pre), post = static_cast<int>(ch.post);
        ImGui::SetNextItemWidth(96);
        const bool a = ImGui::Combo("Before", &pre, kWrapLabels, static_cast<int>(std::size(kWrapLabels)));
        kit::tooltip("What the active channel does before its first key");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(96);
        const bool b = ImGui::Combo("After", &post, kWrapLabels, static_cast<int>(std::size(kWrapLabels)));
        kit::tooltip("What the active channel does after its last key");
        if (a || b) (void)curve_set_wrap(cv_channel_, static_cast<CurveWrap>(pre), static_cast<CurveWrap>(post));
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Frame")) cv_frame_ = true;
    kit::tooltip("Fit the view to the keys (F)");
    ImGui::SameLine();
    ImGui::Checkbox("Snap", &cv_snap_);
    kit::tooltip("Dragged keys land on the grid lines, or on the steps set here");
    if (cv_snap_) {
        float st = cv_snap_time_, sv = cv_snap_value_;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(60);
        bool edit = ImGui::DragFloat("##snap_t", &st, 0.01f, 0.0f, 1e6f, st > 0 ? "t %.3g" : "t grid");
        kit::tooltip("Time step; 0 follows the grid lines");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(60);
        edit |= ImGui::DragFloat("##snap_v", &sv, 0.01f, 0.0f, 1e6f, sv > 0 ? "v %.3g" : "v grid");
        kit::tooltip("Value step; 0 follows the grid lines");
        if (edit) set_curve_snap_step(st, sv);
    }

    // Canvas.
    const float bottom = ImGui::GetFrameHeightWithSpacing() * 2.6f;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 size(std::max(ImGui::GetContentRegionAvail().x, 80.0f), std::max(ImGui::GetContentRegionAvail().y - bottom, 60.0f));
    const ImVec2 p1(p0.x + size.x, p0.y + size.y);
    auto visible = [&](std::size_t i) { return i >= 32 || (cv_hidden_ & (1u << i)) == 0; };

    if (cv_frame_) {
        cv_frame_ = false;
        const auto range = c.range();
        float t0 = range ? range->first : 0.0f, t1 = range ? range->second : 1.0f;
        if (t1 - t0 < 1e-3f) t0 -= 0.5f, t1 += 0.5f;
        float lo = 1e30f, hi = -1e30f;
        for (std::size_t i = 0; i < c.channels.size(); ++i) {
            if (!visible(i)) continue;
            for (int s = 0; s <= 200; ++s) {
                const float v = c.channels[i].evaluate(t0 + (t1 - t0) * static_cast<float>(s) / 200.0f);
                lo = std::min(lo, v);
                hi = std::max(hi, v);
            }
        }
        if (lo > hi) lo = 0, hi = 1;
        if (hi - lo < 1e-3f) lo -= 0.5f, hi += 0.5f;
        const float mt = (t1 - t0) * 0.08f, mv = (hi - lo) * 0.12f;
        cv_t0_ = t0 - mt;
        cv_t1_ = t1 + mt;
        cv_lo_ = lo - mv;
        cv_hi_ = hi + mv;
    }
    if (!(cv_t1_ - cv_t0_ > 1e-6f)) cv_t1_ = cv_t0_ + 1;
    if (!(cv_hi_ - cv_lo_ > 1e-6f)) cv_hi_ = cv_lo_ + 1;
    const float sx = (size.x - 2 * kPad) / (cv_t1_ - cv_t0_); // pixels per time unit
    const float sy = (size.y - 2 * kPad) / (cv_hi_ - cv_lo_); // pixels per value unit
    auto tx = [&](float t) { return p0.x + kPad + (t - cv_t0_) * sx; };
    auto xt = [&](float x) { return (x - p0.x - kPad) / sx + cv_t0_; };
    auto vy = [&](float v) { return p1.y - kPad - (v - cv_lo_) * sy; };
    auto yv = [&](float y) { return (p1.y - kPad - y) / sy + cv_lo_; };

    ImGui::InvisibleButton("##cv_canvas", size, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle);
    const bool hovered = ImGui::IsItemHovered();
    const ImVec2 mouse = io.MousePos;
    if (hovered && io.MouseWheel != 0.0f) { // wheel: zoom around the mouse (Shift: time only, Ctrl: values only)
        const float f = std::pow(1.15f, -io.MouseWheel);
        const float at_t = xt(mouse.x), at_v = yv(mouse.y);
        if (!io.KeyCtrl) {
            cv_t0_ = at_t + (cv_t0_ - at_t) * f;
            cv_t1_ = at_t + (cv_t1_ - at_t) * f;
        }
        if (!io.KeyShift) {
            cv_lo_ = at_v + (cv_lo_ - at_v) * f;
            cv_hi_ = at_v + (cv_hi_ - at_v) * f;
        }
    }
    if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Middle, 0.0f)) {
        const float dt = io.MouseDelta.x / sx, dv = io.MouseDelta.y / sy;
        cv_t0_ -= dt;
        cv_t1_ -= dt;
        cv_lo_ += dv;
        cv_hi_ += dv;
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(p0, p1, true);
    dl->AddRectFilled(p0, p1, ImGui::GetColorU32(tk::kSurfaceSunken));
    const ImU32 grid = IM_COL32(50, 52, 60, 255), axis = IM_COL32(95, 98, 110, 255), label = ImGui::GetColorU32(tk::kTextMuted);
    const float vstep = nice_step(40.0f / sy);
    for (float v = std::ceil(cv_lo_ / vstep) * vstep; v <= cv_hi_; v += vstep) {
        const bool zero = std::abs(v) < vstep * 0.01f;
        dl->AddLine(ImVec2(p0.x, vy(v)), ImVec2(p1.x, vy(v)), zero ? axis : grid);
        dl->AddText(ImVec2(p0.x + 3, vy(v) - 14), label, std::format("{:g}", zero ? 0.0f : v).c_str());
    }
    const float tstep = nice_step(70.0f / sx);
    const float snap_t = cv_snap_time_ > 0 ? cv_snap_time_ : tstep;
    const float snap_v = cv_snap_value_ > 0 ? cv_snap_value_ : vstep;
    for (float t = std::ceil(cv_t0_ / tstep) * tstep; t <= cv_t1_; t += tstep) {
        const bool zero = std::abs(t) < tstep * 0.01f;
        dl->AddLine(ImVec2(tx(t), p0.y), ImVec2(tx(t), p1.y), zero ? axis : grid);
        dl->AddText(ImVec2(tx(t) + 3, p1.y - 16), label, std::format("{:g}", zero ? 0.0f : t).c_str());
    }

    // Curves: inactive channels first so the active one draws on top.
    const int samples = std::max(2, static_cast<int>(size.x / 2.0f));
    std::vector<ImVec2> pts;
    auto draw_channel = [&](std::size_t i, bool active) {
        const CurveChannel& ch = c.channels[i];
        const ImU32 col = channel_color(c, i);
        const ImU32 dim = (col & 0x00ffffffu) | (active ? 0x70000000u : 0x40000000u);
        const auto range = ch.range();
        pts.clear();
        std::vector<ImVec2> inside;
        for (int s = 0; s <= samples; ++s) {
            const float t = cv_t0_ + (cv_t1_ - cv_t0_) * static_cast<float>(s) / static_cast<float>(samples);
            const ImVec2 p(tx(t), vy(ch.evaluate(t)));
            pts.push_back(p);
            if (range && t >= range->first && t <= range->second) inside.push_back(p);
        }
        dl->AddPolyline(pts.data(), static_cast<int>(pts.size()), dim, 1.0f);
        if (inside.size() > 1) dl->AddPolyline(inside.data(), static_cast<int>(inside.size()), active ? col : ((col & 0x00ffffffu) | 0xA0000000u), active ? 2.0f : 1.5f);
        for (const CurveKey& k : ch.keys) {
            const ImVec2 kp(tx(k.time), vy(k.value));
            if (active) dl->AddRectFilled(ImVec2(kp.x - 4, kp.y - 4), ImVec2(kp.x + 4, kp.y + 4), col);
            else dl->AddCircleFilled(kp, 2.5f, dim);
        }
    };
    for (std::size_t i = 0; i < c.channels.size(); ++i)
        if (i != cv_channel_ && visible(i)) draw_channel(i, false);
    draw_channel(cv_channel_, true);

    // The selected key's tangent handles (cubic segments only).
    CurveChannel& ch = c.channels[cv_channel_];
    // The time from key k to its neighbour on `side` (1 = previous, 2 = next); 0 when there is none.
    auto side_span = [&](std::size_t k, int side) {
        if (side == 1) return k > 0 ? ch.keys[k].time - ch.keys[k - 1].time : 0.0f;
        return k + 1 < ch.keys.size() ? ch.keys[k + 1].time - ch.keys[k].time : 0.0f;
    };
    auto handle_pos = [&](std::size_t k, int side) {
        const CurveKey& key = ch.keys[k];
        const gameplay::CurveSlopes s = ch.slopes(k);
        const float m = side == 1 ? s.in : s.out;
        const float w = side == 1 ? key.in_weight : key.out_weight;
        if (w != gameplay::kCurveDefaultWeight) { // a weighted handle (ADR-1373) shows where it really reaches
            const float dt = (side == 1 ? -1.0f : 1.0f) * w * side_span(k, side);
            return ImVec2(tx(key.time + dt), vy(key.value + m * dt));
        }
        float dx = sx, dy = -m * sy;
        const float len = std::sqrt(dx * dx + dy * dy);
        dx = dx / std::max(len, 1e-6f) * kHandlePx;
        dy = dy / std::max(len, 1e-6f) * kHandlePx;
        const float dir = side == 1 ? -1.0f : 1.0f;
        return ImVec2(tx(key.time) + dir * dx, vy(key.value) + dir * dy);
    };
    auto has_handle = [&](std::size_t k, int side) {
        if (side == 2) return k + 1 < ch.keys.size() && ch.keys[k].interp == CurveInterp::Cubic;
        return k > 0 && ch.keys[k - 1].interp == CurveInterp::Cubic;
    };
    for (std::size_t k : cv_sel_) {
        const ImVec2 kp(tx(ch.keys[k].time), vy(ch.keys[k].value));
        dl->AddRect(ImVec2(kp.x - 5, kp.y - 5), ImVec2(kp.x + 5, kp.y + 5), ImGui::GetColorU32(tk::kAccent), 0.0f, 1.5f);
    }
    if (cv_key_) {
        const std::size_t k = *cv_key_;
        const ImVec2 kp(tx(ch.keys[k].time), vy(ch.keys[k].value));
        dl->AddRect(ImVec2(kp.x - 6, kp.y - 6), ImVec2(kp.x + 6, kp.y + 6), ImGui::GetColorU32(tk::kAccent), 0.0f, 2.0f);
        for (int side : {1, 2}) {
            if (!has_handle(k, side)) continue;
            const ImVec2 h = handle_pos(k, side);
            dl->AddLine(kp, h, IM_COL32(200, 200, 200, 180));
            dl->AddCircleFilled(h, 4.0f, IM_COL32(230, 230, 230, 255));
        }
    }

    // Hit testing: handles of the selected key first, then keys of the active channel.
    struct Hit {
        std::size_t key{0};
        int handle{-1};
    } hit;
    if (hovered && !cv_drag_) {
        float best = 8.0f;
        auto consider = [&](ImVec2 p, std::size_t k, int handle) {
            const float d = std::hypot(p.x - mouse.x, p.y - mouse.y);
            if (d < best) best = d, hit = {k, handle};
        };
        if (cv_key_)
            for (int side : {1, 2})
                if (has_handle(*cv_key_, side)) consider(handle_pos(*cv_key_, side), *cv_key_, side);
        if (hit.handle < 0)
            for (std::size_t k = 0; k < ch.keys.size(); ++k) consider(ImVec2(tx(ch.keys[k].time), vy(ch.keys[k].value)), k, 0);
    }
    cv_hover_t_ = hovered ? std::optional<float>(xt(mouse.x)) : std::nullopt;
    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        cv_toggle_on_release_ = false;
        const bool in_sel = std::ranges::binary_search(cv_sel_, hit.key);
        if (hit.handle == 0 && io.KeyShift) { // Shift-click adds a key, or takes it out on release
            if (in_sel) cv_toggle_on_release_ = true;
            else {
                std::vector<std::size_t> sel = cv_sel_;
                sel.push_back(hit.key);
                cv_key_ = hit.key;
                curve_select_keys(std::move(sel));
            }
            cv_key_ = hit.key;
            cv_drag_ = CurveDrag{hit.key, 0, false};
        } else if (hit.handle == 0) { // a selected key keeps the group, so it can be dragged together
            cv_key_ = hit.key;
            if (!in_sel) cv_sel_ = {hit.key};
            cv_drag_ = CurveDrag{hit.key, 0, false};
        } else if (hit.handle > 0) {
            cv_key_ = hit.key;
            cv_drag_ = CurveDrag{hit.key, hit.handle, false};
        } else {
            if (!io.KeyShift) cv_key_.reset(), cv_sel_.clear();
            cv_box_ = math::Vec2{mouse.x, mouse.y};
        }
    }
    if (cv_box_) { // box selection: keys of the active channel inside the rectangle
        const ImVec2 a(std::min(cv_box_->x, mouse.x), std::min(cv_box_->y, mouse.y)), b(std::max(cv_box_->x, mouse.x), std::max(cv_box_->y, mouse.y));
        const bool big = b.x - a.x > 3 || b.y - a.y > 3;
        if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (big) {
                dl->AddRectFilled(a, b, (ImGui::GetColorU32(tk::kAccent) & 0x00ffffffu) | 0x30000000u);
                dl->AddRect(a, b, ImGui::GetColorU32(tk::kAccent));
            }
        } else {
            if (big) {
                std::vector<std::size_t> sel = io.KeyShift ? cv_sel_ : std::vector<std::size_t>{};
                for (std::size_t k = 0; k < ch.keys.size(); ++k) {
                    const float x = tx(ch.keys[k].time), y = vy(ch.keys[k].value);
                    if (x >= a.x && x <= b.x && y >= a.y && y <= b.y) sel.push_back(k);
                }
                curve_select_keys(std::move(sel));
            }
            cv_box_.reset();
        }
    }
    if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && hit.handle < 0)
        (void)curve_add_key(cv_channel_, xt(mouse.x), io.KeyCtrl ? std::optional<float>(yv(mouse.y)) : std::nullopt);
    if (cv_drag_ && ImGui::IsMouseDown(ImGuiMouseButton_Left) && cv_drag_->key < ch.keys.size()) {
        if (!cv_drag_->started && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 2.0f)) {
            cv_drag_->started = true;
            cv_drag_from_ = ch.keys;
            cv_checkpoint(); // one undo step per drag
        }
        if (cv_drag_->started && cv_drag_->handle == 0 && cv_sel_.size() > 1 && cv_drag_from_.size() == ch.keys.size()) {
            // The whole selection moves by the dragged key's offset and keeps its order.
            const CurveKey& from = cv_drag_from_[cv_drag_->key];
            float t = xt(mouse.x), v = yv(mouse.y);
            if (cv_snap_) t = snap_to(t, snap_t), v = snap_to(v, snap_v);
            const auto [lo, hi] = group_time_range(cv_drag_from_, cv_sel_, 1e-4f * (cv_t1_ - cv_t0_));
            const float dt = io.KeyCtrl ? 0.0f : std::clamp(t - from.time, std::min(lo, 0.0f), std::max(hi, 0.0f));
            const float dv = io.KeyShift ? 0.0f : v - from.value;
            for (std::size_t i : cv_sel_) {
                ch.keys[i].time = cv_drag_from_[i].time + dt;
                ch.keys[i].value = cv_drag_from_[i].value + dv;
            }
        } else if (cv_drag_->started) {
            CurveKey& k = ch.keys[cv_drag_->key];
            if (cv_drag_->handle == 0) {
                float t = cv_snap_ ? snap_to(xt(mouse.x), snap_t) : xt(mouse.x);
                const float v = io.KeyShift ? k.value : (cv_snap_ ? snap_to(yv(mouse.y), snap_v) : yv(mouse.y)); // Shift: time only
                // Keys keep their order while dragged: stop just short of the neighbours.
                const float gap = 1e-4f * (cv_t1_ - cv_t0_);
                if (cv_drag_->key > 0) t = std::max(t, ch.keys[cv_drag_->key - 1].time + gap);
                if (cv_drag_->key + 1 < ch.keys.size()) t = std::min(t, ch.keys[cv_drag_->key + 1].time - gap);
                if (!io.KeyCtrl) k.time = t; // Ctrl: value only
                k.value = v;
            } else {
                const float dt = xt(mouse.x) - k.time;
                const float dv = yv(mouse.y) - k.value;
                float slope = std::abs(dt) > 1e-6f ? dv / dt : (dv > 0 ? 1e4f : -1e4f);
                slope = std::clamp(slope, -1e4f, 1e4f);
                const gameplay::CurveSlopes s = ch.slopes(cv_drag_->key);
                // Ctrl, or a handle that is already weighted, also sets the handle's weight from
                // how far along the segment it is dragged (ADR-1373).
                float& weight = cv_drag_->handle == 1 ? k.in_weight : k.out_weight;
                if (const float span = side_span(cv_drag_->key, cv_drag_->handle); span > 0 && (io.KeyCtrl || weight != gameplay::kCurveDefaultWeight))
                    weight = std::clamp(std::abs(dt) / span, 0.01f, 1.0f);
                if (io.KeyAlt || k.tangent == CurveTangent::Broken) {
                    k.tangent = CurveTangent::Broken;
                    k.in_slope = cv_drag_->handle == 1 ? slope : s.in;
                    k.out_slope = cv_drag_->handle == 2 ? slope : s.out;
                } else {
                    k.tangent = CurveTangent::User;
                    k.out_slope = slope;
                    k.in_slope = slope;
                }
            }
        }
    } else if (cv_drag_) {
        if (!cv_drag_->started && cv_toggle_on_release_) { // Shift-click on a selected key: take it out
            std::vector<std::size_t> sel = cv_sel_;
            std::erase(sel, cv_drag_->key);
            cv_key_.reset();
            curve_select_keys(std::move(sel));
        }
        cv_toggle_on_release_ = false;
        cv_drag_.reset();
    }
    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        if (hit.handle == 0) {
            cv_key_ = hit.key;
            if (!std::ranges::binary_search(cv_sel_, hit.key)) cv_sel_ = {hit.key};
        }
        ImGui::OpenPopup(cv_key_ && hit.handle == 0 ? "##cv_key_menu" : "##cv_canvas_menu");
        cv_probe_ = xt(mouse.x);
    }
    if (hovered && !cv_drag_) {
        const float t = xt(mouse.x);
        dl->AddLine(ImVec2(mouse.x, p0.y), ImVec2(mouse.x, p1.y), IM_COL32(255, 255, 255, 28));
        const std::string tip = std::format("t {:.3g}   {} {:.4g}", t, ch.name, ch.evaluate(t));
        dl->AddText(ImVec2(mouse.x + 6, p0.y + 4), ImGui::GetColorU32(tk::kText), tip.c_str());
    }
    dl->PopClipRect();

    if (ImGui::BeginPopup("##cv_key_menu")) {
        if (cv_key_ && *cv_key_ < ch.keys.size()) {
            CurveKey k = ch.keys[*cv_key_];
            auto interp_item = [&](int i, const char* item_label) {
                if (ImGui::MenuItem(item_label, nullptr, k.interp == static_cast<CurveInterp>(i))) {
                    k.interp = static_cast<CurveInterp>(i);
                    (void)curve_set_key(cv_channel_, *cv_key_, k);
                }
            };
            for (int i = 0; i < 3; ++i) interp_item(i, kInterpLabels[i]);
            // Easings (ADR-1391), one submenu per family with In, Out and In Out.
            if (ImGui::BeginMenu("Easing")) {
                for (int f = 0; f < static_cast<int>(std::size(kEaseFamilies)); ++f) {
                    const int first = 3 + 3 * f;
                    if (ImGui::BeginMenu(kEaseFamilies[f])) {
                        interp_item(first, "In");
                        interp_item(first + 1, "Out");
                        interp_item(first + 2, "In Out");
                        ImGui::EndMenu();
                    }
                }
                ImGui::EndMenu();
            }
            // CSS steps() and cubic-bezier() (ADR-1417); their parameters are in the key bar.
            interp_item(static_cast<int>(CurveInterp::Steps), kInterpLabels[static_cast<int>(CurveInterp::Steps)]);
            interp_item(static_cast<int>(CurveInterp::CubicBezier), kInterpLabels[static_cast<int>(CurveInterp::CubicBezier)]);
            // CSS linear() points and the damped spring (ADR-1440).
            interp_item(static_cast<int>(CurveInterp::Points), kInterpLabels[static_cast<int>(CurveInterp::Points)]);
            interp_item(static_cast<int>(CurveInterp::Spring), kInterpLabels[static_cast<int>(CurveInterp::Spring)]);
            ImGui::Separator();
            for (int i = 0; i < 4; ++i)
                if (ImGui::MenuItem(kTangentLabels[i], nullptr, k.tangent == static_cast<CurveTangent>(i))) {
                    const gameplay::CurveSlopes s = ch.slopes(*cv_key_); // keep the shape when switching to User/Broken
                    k.tangent = static_cast<CurveTangent>(i);
                    k.in_slope = s.in;
                    k.out_slope = k.tangent == CurveTangent::User ? 0.5f * (s.in + s.out) : s.out;
                    (void)curve_set_key(cv_channel_, *cv_key_, k);
                }
            ImGui::Separator();
            if (ImGui::MenuItem(cv_sel_.size() > 1 ? "Delete Keys" : "Delete Key", "Del")) (void)curve_remove_keys(cv_channel_, cv_sel_);
            if (ImGui::MenuItem(cv_sel_.size() > 1 ? "Copy Keys" : "Copy Key", "Ctrl+C")) (void)curve_copy_keys();
        }
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopup("##cv_canvas_menu")) {
        if (ImGui::MenuItem("Add Key Here")) (void)curve_add_key(cv_channel_, cv_probe_);
        if (ImGui::MenuItem("Paste Keys Here", "Ctrl+V", false, !cv_clip_.empty()))
            if (auto r = curve_paste_keys(cv_channel_, cv_probe_); !r) notify(r.error().message, true);
        if (ImGui::MenuItem("Select All Keys", "Ctrl+A")) {
            std::vector<std::size_t> all(ch.keys.size());
            for (std::size_t i = 0; i < all.size(); ++i) all[i] = i;
            curve_select_keys(std::move(all));
        }
        if (ImGui::MenuItem("Frame All", "F")) cv_frame_ = true;
        ImGui::EndPopup();
    }

    // Selected key: exact numbers and modes.
    if (!ImGui::IsAnyItemActive()) cv_field_edit_ = false;
    if (cv_key_ && *cv_key_ < ch.keys.size() && cv_sel_.size() > 1) {
        // Several keys: Time and Value move them all by the primary key's change, the modes apply
        // to every one (ADR-1308).
        const CurveKey& pk = ch.keys[*cv_key_];
        float t = pk.time, v = pk.value;
        ImGui::SetNextItemWidth(90);
        const bool mt = ImGui::DragFloat("Time", &t, 0.01f, 0, 0, "%.4g");
        kit::tooltip("Moves every selected key by the same amount");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        const bool mv = ImGui::DragFloat("Value", &v, 0.01f, 0, 0, "%.4g");
        kit::tooltip("Moves every selected key by the same amount");
        if ((mt || mv) && std::isfinite(t) && std::isfinite(v)) {
            const auto [lo, hi] = group_time_range(ch.keys, cv_sel_, 2 * kSameTime);
            const float dt = std::clamp(t - pk.time, std::min(lo, 0.0f), std::max(hi, 0.0f)), dv = v - pk.value;
            bool finite = true;
            for (std::size_t i : cv_sel_) finite &= std::isfinite(ch.keys[i].time + dt) && std::isfinite(ch.keys[i].value + dv);
            if (finite && (dt != 0 || dv != 0)) {
                if (!cv_field_edit_) cv_checkpoint(); // one undo step per field drag
                cv_field_edit_ = true;
                for (std::size_t i : cv_sel_) ch.keys[i].time += dt, ch.keys[i].value += dv;
            }
        }
        ImGui::SameLine();
        const bool same_interp = std::ranges::all_of(cv_sel_, [&](std::size_t i) { return ch.keys[i].interp == pk.interp; });
        const bool same_tangent = std::ranges::all_of(cv_sel_, [&](std::size_t i) { return ch.keys[i].tangent == pk.tangent; });
        int interp = same_interp ? static_cast<int>(pk.interp) : -1, tangent = same_tangent ? static_cast<int>(pk.tangent) : -1;
        ImGui::SetNextItemWidth(136);
        if (ImGui::Combo("Segment", &interp, kInterpLabels, kInterpLabelCount) && interp >= 0)
            if (auto st = curve_set_keys_interp(cv_channel_, cv_sel_, static_cast<CurveInterp>(interp)); !st) notify(st.error().message, true);
        kit::tooltip(same_interp ? "How the curve goes from each selected key to the next" : "The selected keys use different modes");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        if (ImGui::Combo("Tangent", &tangent, kTangentLabels, 4) && tangent >= 0)
            if (auto st = curve_set_keys_tangent(cv_channel_, cv_sel_, static_cast<CurveTangent>(tangent)); !st) notify(st.error().message, true);
        // Slopes for every selected key at once (ADR-1450): the fields show the primary key's.
        // All User keys share one Slope field; otherwise In and Out set each side, making the
        // keys Broken.
        const bool all_user = std::ranges::all_of(cv_sel_, [&](std::size_t i) { return ch.keys[i].tangent == CurveTangent::User; });
        const gameplay::CurveSlopes ps = ch.slopes(*cv_key_);
        if (all_user) {
            float sl = ps.out;
            ImGui::SameLine();
            ImGui::SetNextItemWidth(70);
            if (ImGui::DragFloat("Slope", &sl, 0.01f, 0, 0, "%.3g"))
                if (auto st = curve_set_keys_slopes(cv_channel_, cv_sel_, sl, sl, true); !st) notify(st.error().message, true);
            kit::tooltip("Gives every selected key this slope");
        } else {
            float si = ps.in, so = ps.out;
            ImGui::SameLine();
            ImGui::SetNextItemWidth(70);
            if (ImGui::DragFloat("In", &si, 0.01f, 0, 0, "%.3g"))
                if (auto st = curve_set_keys_slopes(cv_channel_, cv_sel_, si, std::nullopt, true); !st) notify(st.error().message, true);
            kit::tooltip("Gives every selected key this arriving slope (the keys become Broken)");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(70);
            if (ImGui::DragFloat("Out", &so, 0.01f, 0, 0, "%.3g"))
                if (auto st = curve_set_keys_slopes(cv_channel_, cv_sel_, std::nullopt, so, true); !st) notify(st.error().message, true);
            kit::tooltip("Gives every selected key this leaving slope (the keys become Broken)");
        }
        // Handle weights for every selected key with a cubic side (ADR-1587); the fields show the
        // primary key's (or the first selected key's that has the side).
        const auto first_with = [&](bool in_side) -> std::optional<std::size_t> {
            if (in_side ? gameplay::curve_key_has_in_handle(ch, *cv_key_) : gameplay::curve_key_has_out_handle(ch, *cv_key_)) return *cv_key_;
            for (std::size_t i : cv_sel_)
                if (in_side ? gameplay::curve_key_has_in_handle(ch, i) : gameplay::curve_key_has_out_handle(ch, i)) return i;
            return std::nullopt;
        };
        const std::optional<std::size_t> win = first_with(true), wout = first_with(false);
        if (win) {
            float w = ch.keys[*win].in_weight;
            ImGui::SameLine();
            ImGui::SetNextItemWidth(60);
            if (ImGui::DragFloat("In weight", &w, 0.005f, 0.01f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp))
                if (auto st = curve_set_keys_weights(cv_channel_, cv_sel_, w, std::nullopt, true); !st) notify(st.error().message, true);
            kit::tooltip("Gives every selected key with a cubic segment arriving this handle weight (1/3 is unweighted)");
        }
        if (wout) {
            float w = ch.keys[*wout].out_weight;
            ImGui::SameLine();
            ImGui::SetNextItemWidth(60);
            if (ImGui::DragFloat("Out weight", &w, 0.005f, 0.01f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp))
                if (auto st = curve_set_keys_weights(cv_channel_, cv_sel_, std::nullopt, w, true); !st) notify(st.error().message, true);
            kit::tooltip("Gives every selected key with a cubic segment leaving this handle weight (1/3 is unweighted)");
        }
        if (std::ranges::any_of(cv_sel_, [&](std::size_t i) {
                return (gameplay::curve_key_has_in_handle(ch, i) && ch.keys[i].in_weight != gameplay::kCurveDefaultWeight) ||
                       (gameplay::curve_key_has_out_handle(ch, i) && ch.keys[i].out_weight != gameplay::kCurveDefaultWeight);
            })) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Unweight"))
                if (auto st = curve_set_keys_weights(cv_channel_, cv_sel_, gameplay::kCurveDefaultWeight, gameplay::kCurveDefaultWeight); !st)
                    notify(st.error().message, true);
        }
        ImGui::SameLine();
        ImGui::TextColored(tk::kTextMuted, "%zu keys", cv_sel_.size());
    } else if (cv_key_ && *cv_key_ < ch.keys.size()) {
        CurveKey k = ch.keys[*cv_key_];
        bool changed = false;
        ImGui::SetNextItemWidth(90);
        changed |= ImGui::DragFloat("Time", &k.time, 0.01f, 0, 0, "%.4g");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        changed |= ImGui::DragFloat("Value", &k.value, 0.01f, 0, 0, "%.4g");
        ImGui::SameLine();
        int interp = static_cast<int>(k.interp), tangent = static_cast<int>(k.tangent);
        ImGui::SetNextItemWidth(136);
        if (ImGui::Combo("Segment", &interp, kInterpLabels, kInterpLabelCount)) k.interp = static_cast<CurveInterp>(interp), changed = true;
        kit::tooltip("How the curve goes from this key to the next");
        // Parameters of the CSS-style segments (ADR-1417).
        if (k.interp == CurveInterp::Steps) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(70);
            int steps = static_cast<int>(k.steps);
            const int lowest = k.jump == gameplay::CurveStepJump::None ? 2 : 1;
            if (ImGui::DragInt("Steps", &steps, 0.1f, lowest, static_cast<int>(gameplay::kCurveMaxSteps), "%d", ImGuiSliderFlags_AlwaysClamp))
                k.steps = static_cast<std::uint32_t>(std::clamp(steps, lowest, static_cast<int>(gameplay::kCurveMaxSteps))), changed = true;
            kit::tooltip("How many equal steps the value takes to the next key, like CSS steps(n)");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(70);
            int jump = static_cast<int>(k.jump);
            if (ImGui::Combo("Jump", &jump, kJumpLabels, 4) && jump >= 0) {
                k.jump = static_cast<gameplay::CurveStepJump>(jump);
                if (k.jump == gameplay::CurveStepJump::None && k.steps < 2) k.steps = 2;
                changed = true;
            }
            kit::tooltip("End: jump at the end of each step. Start: jump at its start. None: hold both values for a step. Both: jump at both ends");
        }
        if (k.interp == CurveInterp::CubicBezier) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(200);
            std::array<float, 4> b = k.bezier;
            if (ImGui::DragFloat4("Bezier", b.data(), 0.005f, 0, 0, "%.3g")) {
                b[0] = std::clamp(b[0], 0.0f, 1.0f); // CSS keeps the x coordinates in [0, 1]
                b[2] = std::clamp(b[2], 0.0f, 1.0f);
                if (std::ranges::all_of(b, [](float v) { return std::isfinite(v); })) k.bezier = b, changed = true;
            }
            kit::tooltip("x1, y1, x2, y2 of a CSS cubic-bezier(). x stays in 0 to 1; y below 0 or above 1 overshoots");
            ImGui::SameLine();
            if (ImGui::SmallButton("Preset")) ImGui::OpenPopup("##cv_bezier_presets");
            if (ImGui::BeginPopup("##cv_bezier_presets")) {
                for (const auto& preset : kBezierPresets)
                    if (ImGui::MenuItem(preset.name, nullptr, k.bezier == preset.p)) k.bezier = preset.p, changed = true;
                ImGui::EndPopup();
            }
        }
        // CSS linear() points and the spring's two numbers (ADR-1440).
        if (k.interp == CurveInterp::Points) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(260);
            if (!cv_points_editing_) cv_points_text_ = gameplay::format_css_linear(k.points);
            const bool enter = ImGui::InputText("linear()", &cv_points_text_, ImGuiInputTextFlags_EnterReturnsTrue);
            cv_points_editing_ = ImGui::IsItemActive();
            if (enter || ImGui::IsItemDeactivatedAfterEdit()) {
                if (auto parsed = gameplay::parse_css_linear(cv_points_text_)) {
                    k.points = std::move(*parsed);
                    changed = true;
                    cv_points_error_.clear();
                } else {
                    cv_points_error_ = parsed.error().message;
                }
                cv_points_editing_ = false;
            }
            kit::tooltip("The stops of a CSS linear() easing: an output, then optionally where it is reached (0% to 100%). Paste one from a CSS "
                         "easing generator; Enter applies it");
            ImGui::SameLine();
            if (ImGui::SmallButton("Preset##pts")) ImGui::OpenPopup("##cv_linear_presets");
            if (ImGui::BeginPopup("##cv_linear_presets")) {
                for (const auto& preset : kLinearPresets)
                    if (ImGui::MenuItem(preset.name))
                        if (auto parsed = gameplay::parse_css_linear(preset.css)) k.points = std::move(*parsed), changed = true, cv_points_error_.clear();
                ImGui::EndPopup();
            }
            if (!cv_points_error_.empty()) {
                ImGui::SameLine();
                ImGui::TextColored(tk::kDanger, "%s", cv_points_error_.c_str());
            }
        }
        if (k.interp == CurveInterp::Spring) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(150);
            std::array<float, 2> sp = k.spring;
            if (ImGui::DragFloat2("Spring", sp.data(), 0.01f, 0, 0, "%.3g")) {
                sp[0] = std::clamp(std::isfinite(sp[0]) ? sp[0] : gameplay::kCurveDefaultSpring[0], gameplay::kCurveMinDamping, gameplay::kCurveMaxDamping);
                sp[1] = std::clamp(std::isfinite(sp[1]) ? sp[1] : gameplay::kCurveDefaultSpring[1], gameplay::kCurveMinFrequency, gameplay::kCurveMaxFrequency);
                k.spring = sp, changed = true;
            }
            kit::tooltip("Damping and oscillations. Damping below 1 rings past the next key, 1 settles fastest without overshoot, above 1 "
                         "creeps in. Oscillations is how many times the undamped spring would swing in this segment");
        }
        // Back overshoot and elastic amplitude and period (ADR-1442).
        if (gameplay::is_curve_back(k.interp)) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(80);
            float ov = k.overshoot;
            if (ImGui::DragFloat("Overshoot", &ov, 0.01f, gameplay::kCurveMinOvershoot, gameplay::kCurveMaxOvershoot, "%.3g", ImGuiSliderFlags_AlwaysClamp)) {
                k.overshoot = std::isfinite(ov) ? ov : gameplay::kCurveDefaultOvershoot;
                changed = true;
            }
            kit::tooltip("How far back eases swing past their ends; 1.70158 is the standard back (about 10%), 0 is a plain cubic");
        }
        if (gameplay::is_curve_elastic(k.interp)) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(150);
            std::array<float, 2> el = k.elastic;
            if (ImGui::DragFloat2("Elastic", el.data(), 0.01f, 0, 0, "%.3g")) {
                el[0] = std::clamp(std::isfinite(el[0]) ? el[0] : gameplay::kCurveDefaultElastic[0], gameplay::kCurveMinAmplitude, gameplay::kCurveMaxAmplitude);
                el[1] = std::clamp(std::isfinite(el[1]) ? el[1] : gameplay::kCurveDefaultElastic[1], gameplay::kCurveMinPeriod, gameplay::kCurveMaxPeriod);
                k.elastic = el, changed = true;
            }
            kit::tooltip("Amplitude and period. Amplitude 1 is the standard wave and larger swings further past the key; the period is "
                         "the length of one wobble as a fraction of the segment (0.3 by default, 1.5 times that for in-out)");
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(90);
        if (ImGui::Combo("Tangent", &tangent, kTangentLabels, 4)) {
            const gameplay::CurveSlopes s = ch.slopes(*cv_key_);
            k.tangent = static_cast<CurveTangent>(tangent);
            k.in_slope = s.in;
            k.out_slope = k.tangent == CurveTangent::User ? 0.5f * (s.in + s.out) : s.out;
            changed = true;
        }
        kit::tooltip("Auto: smooth without overshoot. Flat: level. User: one slope. Broken: separate in and out slopes");
        if (k.tangent == CurveTangent::Broken) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(70);
            changed |= ImGui::DragFloat("In", &k.in_slope, 0.01f, 0, 0, "%.3g");
        }
        if (k.tangent == CurveTangent::User || k.tangent == CurveTangent::Broken) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(70);
            changed |= ImGui::DragFloat(k.tangent == CurveTangent::User ? "Slope" : "Out", &k.out_slope, 0.01f, 0, 0, "%.3g");
        }
        // Handle weights (ADR-1373) for the cubic sides: how far each handle reaches along its segment.
        const bool in_cubic = *cv_key_ > 0 && ch.keys[*cv_key_ - 1].interp == CurveInterp::Cubic;
        const bool out_cubic = *cv_key_ + 1 < ch.keys.size() && k.interp == CurveInterp::Cubic;
        if (in_cubic) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(60);
            changed |= ImGui::DragFloat("In weight", &k.in_weight, 0.005f, 0.01f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
            kit::tooltip("How far the arriving handle reaches back along the segment (1/3 is unweighted)");
        }
        if (out_cubic) {
            ImGui::SameLine();
            ImGui::SetNextItemWidth(60);
            changed |= ImGui::DragFloat("Out weight", &k.out_weight, 0.005f, 0.01f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
            kit::tooltip("How far the leaving handle reaches along the segment (1/3 is unweighted). Ctrl-drag a handle to weight it");
        }
        if ((in_cubic || out_cubic) && k.weighted()) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Unweight")) k.in_weight = k.out_weight = gameplay::kCurveDefaultWeight, changed = true;
        }
        // A drag of these fields is one undo step: checkpoint on the first change of an edit.
        if (changed && std::isfinite(k.time) && std::isfinite(k.value) && std::isfinite(k.in_slope) && std::isfinite(k.out_slope)) {
            const std::size_t at = *cv_key_;
            bool clash = false;
            for (std::size_t i = 0; i < ch.keys.size(); ++i) clash |= i != at && std::abs(ch.keys[i].time - k.time) <= kSameTime;
            if (!clash) {
                if (!cv_field_edit_) cv_checkpoint();
                cv_field_edit_ = true;
                ch.keys.erase(ch.keys.begin() + static_cast<std::ptrdiff_t>(at));
                cv_key_ = ch.insert(k);
                cv_sel_ = {*cv_key_};
            }
        }
    } else {
        ImGui::TextColored(tk::kTextMuted, "Click a key to edit it; Shift-click or drag a box to select several, Ctrl+C and Ctrl+V copy them. "
                                           "Double-click adds a key on the curve (Ctrl: at the mouse), drag keys (Shift: time only, Ctrl: value only) "
                                           "or handles (Alt breaks, Ctrl weights), right-click for modes, wheel zooms (Shift: time, Ctrl: values), middle-drag pans.");
    }
    ImGui::SetNextItemWidth(120);
    ImGui::DragFloat("Sample at", &cv_probe_, 0.01f, 0, 0, "%.4g");
    ImGui::SameLine();
    std::string values;
    for (const CurveChannel& o : c.channels) values += std::format("{}{} = {:.4g}", values.empty() ? "" : "   ", o.name, o.evaluate(cv_probe_));
    ImGui::TextUnformatted(values.c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton("Copy Lua")) {
        const std::string stem = cv_path_.ends_with(gameplay::kCurveExtension) ? cv_path_.substr(0, cv_path_.size() - gameplay::kCurveExtension.size()) : cv_path_;
        const std::string lua = c.channels.size() == 1 ? std::format("curve.eval(\"{}\", t)", stem) : std::format("curve.sample(\"{}\", t)", stem);
        ImGui::SetClipboardText(lua.c_str());
        notify("Copied " + lua);
    }
    kit::tooltip("Copy the script call that samples this curve");
    ImGui::End();
}

} // namespace gamut::editor
