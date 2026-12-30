// SPDX-License-Identifier: Apache-2.0
// Game accessibility kit (ADR-0609): text scale, subtitles, colour-vision filters, high contrast
// and spoken element names for the in-game UI.
#include "gamut/gameui/accessibility.hpp"

#include "gamut/gameui/localization.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <cmath>
#include <deque>
#include <format>
#include <mutex>

namespace gamut::gameui {
namespace {

using scene::Entity;
using scene::Scene;

constexpr std::size_t kMaxSubtitles = 3;
constexpr std::size_t kMaxAnnouncements = 32;

struct AccessibilityState {
    AccessibilitySettings settings;
    TextMeasure measure; // ADR-1575: set by the UI renderer, empty headless
    std::vector<Subtitle> lines;
    std::uint32_t next_id{1};
    std::deque<std::string> announcements;
    Entity last_focus;
};

AccessibilityState& state_of(Scene& scene) {
    if (auto* s = scene.world().resource<AccessibilityState>()) return *s;
    return scene.world().set_resource<AccessibilityState>();
}

AccessibilitySettings clamped(AccessibilitySettings s) {
    const auto fin = [](float v, float fallback) { return std::isfinite(v) ? v : fallback; };
    s.text_scale = std::clamp(fin(s.text_scale, 1.0f), 0.5f, 3.0f);
    s.subtitle_size = std::clamp(fin(s.subtitle_size, 30.0f), 8.0f, 120.0f);
    s.subtitle_background = std::clamp(fin(s.subtitle_background, 0.6f), 0.0f, 1.0f);
    s.color_strength = std::clamp(fin(s.color_strength, 1.0f), 0.0f, 1.0f);
    if (static_cast<int>(s.color_vision) > static_cast<int>(ColorVision::Achromatopsia)) s.color_vision = ColorVision::None;
    if (static_cast<int>(s.color_filter) > static_cast<int>(ColorFilterMode::Simulate)) s.color_filter = ColorFilterMode::Correct;
    return s;
}

float to_linear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
float to_srgb(float c) {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

// Machado, Oliveira and Fernandes (2009), severity 1, linear RGB.
constexpr std::array<float, 9> kProtan{0.152286f, 1.052583f, -0.204868f, 0.114503f, 0.786281f, 0.099216f, -0.003882f, -0.048116f, 1.051998f};
constexpr std::array<float, 9> kDeutan{0.367322f, 0.860646f, -0.227968f, 0.280085f, 0.672501f, 0.047413f, -0.011820f, 0.042940f, 0.968881f};
constexpr std::array<float, 9> kTritan{1.255528f, -0.076749f, -0.178779f, -0.078411f, 0.930809f, 0.147602f, 0.004733f, 0.691367f, 0.303900f};
constexpr std::array<float, 9> kAchroma{0.2126f, 0.7152f, 0.0722f, 0.2126f, 0.7152f, 0.0722f, 0.2126f, 0.7152f, 0.0722f};

math::Vec3 mul(const std::array<float, 9>& m, math::Vec3 c) {
    return {m[0] * c.x + m[1] * c.y + m[2] * c.z, m[3] * c.x + m[4] * c.y + m[5] * c.z, m[6] * c.x + m[7] * c.y + m[8] * c.z};
}

std::string hex(math::Color c) {
    const auto b = [](float v) { return static_cast<int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
    return std::format("#{:02x}{:02x}{:02x}", b(c.r), b(c.g), b(c.b));
}

// First UiText on `e` or below it, depth first.
const UiTextComponent* first_text(Scene& scene, Entity e, int depth = 0) {
    if (const auto* t = scene.world().get<UiTextComponent>(e)) return t;
    if (depth > 8) return nullptr;
    for (const Entity c : scene.children(e))
        if (const auto* t = first_text(scene, c, depth + 1)) return t;
    return nullptr;
}

} // namespace

const char* to_string(ColorVision v) noexcept {
    switch (v) {
    case ColorVision::None: return "none";
    case ColorVision::Protanopia: return "protanopia";
    case ColorVision::Deuteranopia: return "deuteranopia";
    case ColorVision::Tritanopia: return "tritanopia";
    case ColorVision::Achromatopsia: return "achromatopsia";
    }
    return "none";
}

bool parse_color_vision(std::string_view s, ColorVision& out) noexcept {
    for (int i = 0; i <= static_cast<int>(ColorVision::Achromatopsia); ++i)
        if (s == to_string(static_cast<ColorVision>(i))) {
            out = static_cast<ColorVision>(i);
            return true;
        }
    return false;
}

const AccessibilitySettings& accessibility(Scene& scene) { return state_of(scene).settings; }
void set_accessibility(Scene& scene, const AccessibilitySettings& settings) { state_of(scene).settings = clamped(settings); }

json::Value settings_to_json(const AccessibilitySettings& s) {
    json::Value v = json::Value::object();
    v.set("text_scale", json::Value(static_cast<double>(s.text_scale)));
    v.set("subtitles", json::Value(s.subtitles));
    v.set("subtitle_size", json::Value(static_cast<double>(s.subtitle_size)));
    v.set("subtitle_background", json::Value(static_cast<double>(s.subtitle_background)));
    v.set("subtitle_speaker", json::Value(s.subtitle_speaker));
    v.set("color_vision", json::Value(std::string(to_string(s.color_vision))));
    v.set("color_filter", json::Value(std::string(s.color_filter == ColorFilterMode::Simulate ? "simulate" : "correct")));
    v.set("color_strength", json::Value(static_cast<double>(s.color_strength)));
    v.set("high_contrast", json::Value(s.high_contrast));
    v.set("announce_focus", json::Value(s.announce_focus));
    return v;
}

AccessibilitySettings settings_from_json(const json::Value& v) {
    AccessibilitySettings s;
    if (!v.is_object()) return s;
    s.text_scale = v["text_scale"].as_float(s.text_scale);
    s.subtitles = v["subtitles"].as_bool(s.subtitles);
    s.subtitle_size = v["subtitle_size"].as_float(s.subtitle_size);
    s.subtitle_background = v["subtitle_background"].as_float(s.subtitle_background);
    s.subtitle_speaker = v["subtitle_speaker"].as_bool(s.subtitle_speaker);
    (void)parse_color_vision(v["color_vision"].as_string_or("none"), s.color_vision);
    s.color_filter = v["color_filter"].as_string_or("correct") == "simulate" ? ColorFilterMode::Simulate : ColorFilterMode::Correct;
    s.color_strength = v["color_strength"].as_float(s.color_strength);
    s.high_contrast = v["high_contrast"].as_bool(s.high_contrast);
    s.announce_focus = v["announce_focus"].as_bool(s.announce_focus);
    return clamped(s);
}

std::array<float, 9> color_vision_matrix(ColorVision v, float strength) noexcept {
    constexpr std::array<float, 9> id{1, 0, 0, 0, 1, 0, 0, 0, 1};
    const std::array<float, 9>* m = nullptr;
    switch (v) {
    case ColorVision::Protanopia: m = &kProtan; break;
    case ColorVision::Deuteranopia: m = &kDeutan; break;
    case ColorVision::Tritanopia: m = &kTritan; break;
    case ColorVision::Achromatopsia: m = &kAchroma; break;
    case ColorVision::None: return id;
    }
    const float t = std::isfinite(strength) ? std::clamp(strength, 0.0f, 1.0f) : 1.0f;
    std::array<float, 9> out{};
    for (std::size_t i = 0; i < 9; ++i) out[i] = id[i] + ((*m)[i] - id[i]) * t;
    return out;
}

math::Color filter_color(math::Color srgb, ColorVision v, ColorFilterMode mode, float strength) noexcept {
    if (v == ColorVision::None) return srgb;
    const float t = std::isfinite(strength) ? std::clamp(strength, 0.0f, 1.0f) : 1.0f;
    if (t <= 0.0f) return srgb;
    const math::Vec3 lin{to_linear(std::clamp(srgb.r, 0.0f, 1.0f)), to_linear(std::clamp(srgb.g, 0.0f, 1.0f)),
                         to_linear(std::clamp(srgb.b, 0.0f, 1.0f))};
    math::Vec3 out;
    if (mode == ColorFilterMode::Simulate) {
        out = mul(color_vision_matrix(v, t), lin);
    } else {
        // Daltonization (Fidaner et al.): the difference the viewer cannot see is moved into
        // channels they can, so red/green pairs differ in brightness and blue.
        const math::Vec3 seen = mul(color_vision_matrix(v, 1.0f), lin);
        const math::Vec3 err{lin.x - seen.x, lin.y - seen.y, lin.z - seen.z};
        math::Vec3 shift;
        if (v == ColorVision::Tritanopia) shift = {err.x + 0.7f * err.z, err.y + 0.7f * err.z, 0.0f};
        else if (v == ColorVision::Achromatopsia) shift = {0.0f, 0.0f, 0.0f}; // no hue to move: contrast only
        else shift = {0.0f, 0.7f * err.x + err.y, 0.7f * err.x + err.z};
        out = {lin.x + shift.x * t, lin.y + shift.y * t, lin.z + shift.z * t};
        if (v == ColorVision::Achromatopsia) {
            // Push luminance away from mid grey so light and dark elements stay apart.
            const float y = 0.2126f * lin.x + 0.7152f * lin.y + 0.0722f * lin.z;
            const float k = 1.0f + 0.35f * t;
            const float y2 = std::clamp(0.18f + (y - 0.18f) * k, 0.0f, 1.0f);
            const float g = y > 1e-5f ? y2 / y : 1.0f;
            out = {lin.x * g, lin.y * g, lin.z * g};
        }
    }
    return {to_srgb(out.x), to_srgb(out.y), to_srgb(out.z), srgb.a};
}

math::Color filter_color(Scene& scene, math::Color c) {
    const AccessibilitySettings& s = state_of(scene).settings;
    return filter_color(c, s.color_vision, s.color_filter, s.color_strength);
}

std::uint32_t show_subtitle(Scene& scene, std::string_view text, float seconds, std::string_view speaker, math::Color speaker_color) {
    AccessibilityState& st = state_of(scene);
    Subtitle line;
    line.id = st.next_id++;
    line.text = std::string(text.substr(0, 1024));
    line.speaker = std::string(speaker.substr(0, 128));
    line.speaker_color = speaker_color;
    if (!(seconds > 0.0f) || !std::isfinite(seconds))
        seconds = std::min(10.0f, 1.5f + 0.06f * static_cast<float>(line.text.size()));
    line.remaining = std::min(seconds, 3600.0f);
    if (st.lines.size() >= kMaxSubtitles) st.lines.erase(st.lines.begin());
    st.lines.push_back(std::move(line));
    return st.lines.back().id;
}

void clear_subtitles(Scene& scene) { state_of(scene).lines.clear(); }

void set_text_measure(Scene& scene, TextMeasure measure) { state_of(scene).measure = std::move(measure); }
bool has_text_measure(Scene& scene) { return static_cast<bool>(state_of(scene).measure); }

bool remove_subtitle(Scene& scene, std::uint32_t id) {
    auto& lines = state_of(scene).lines;
    const auto it = std::find_if(lines.begin(), lines.end(), [&](const Subtitle& s) { return s.id == id; });
    if (it == lines.end()) return false;
    lines.erase(it);
    return true;
}

const std::vector<Subtitle>& subtitles(Scene& scene) { return state_of(scene).lines; }

std::string accessible_name(Scene& scene, Entity e) {
    ecs::World& w = scene.world();
    if (!w.alive(e)) return {};
    const auto* acc = w.get<UiAccessibleComponent>(e);
    if (acc && acc->hidden) return {};
    std::string name = acc ? acc->name : std::string();
    if (name.empty()) {
        if (const auto* ti = w.get<UiTextInputComponent>(e)) name = ti->placeholder;
        else if (const UiTextComponent* t = first_text(scene, e)) name = shown_text(*t, localization_of(scene));
    }
    if (name.empty())
        if (const auto* n = w.get<scene::Name>(e)) name = n->value;
    if (const auto* tg = w.get<UiToggleComponent>(e)) name += tg->on ? ", on" : ", off";
    else if (const auto* sl = w.get<UiSliderComponent>(e)) {
        const float range = sl->max_value - sl->min_value;
        const float pct = range != 0.0f ? (sl->value - sl->min_value) / range * 100.0f : 0.0f;
        name += std::format(", {} percent", static_cast<int>(std::lround(std::clamp(pct, 0.0f, 100.0f))));
    } else if (const auto* ti = w.get<UiTextInputComponent>(e)) {
        name += ti->password ? ", password field" : ", text field";
        if (!ti->password && !ti->text.empty()) name += ", " + ti->text;
    } else if (const auto* pb = w.get<UiProgressBarComponent>(e)) {
        name += std::format(", {} percent", static_cast<int>(std::lround(std::clamp(pb->value, 0.0f, 1.0f) * 100.0f)));
    } else if (const auto* b = w.get<UiButtonComponent>(e)) {
        name += b->interactable ? ", button" : ", button, unavailable";
    }
    if (acc && !acc->description.empty()) name += ". " + acc->description;
    return name;
}

void announce(Scene& scene, std::string_view text) {
    if (text.empty()) return;
    auto& q = state_of(scene).announcements;
    if (q.size() >= kMaxAnnouncements) q.pop_front();
    q.emplace_back(text.substr(0, 1024));
}

std::vector<std::string> take_announcements(Scene& scene) {
    auto& q = state_of(scene).announcements;
    std::vector<std::string> out(std::make_move_iterator(q.begin()), std::make_move_iterator(q.end()));
    q.clear();
    return out;
}

void update_accessibility(Scene& scene, float dt) {
    AccessibilityState& st = state_of(scene);
    if (std::isfinite(dt) && dt > 0.0f) {
        for (Subtitle& s : st.lines) s.remaining -= dt;
        std::erase_if(st.lines, [](const Subtitle& s) { return s.remaining <= 0.0f; });
    }
    const Entity f = focused(scene);
    if (f != st.last_focus) {
        st.last_focus = f;
        if (st.settings.announce_focus && !f.is_null())
            if (std::string n = accessible_name(scene, f); !n.empty()) announce(scene, n);
    }
}

void apply_accessibility(Scene& scene, std::vector<DrawItem>& items) {
    AccessibilityState& st = state_of(scene);
    const AccessibilitySettings& s = st.settings;
    if (s.text_scale != 1.0f || s.high_contrast)
        for (DrawItem& d : items) {
            if (d.kind == DrawItem::Kind::Text) {
                d.font_size *= s.text_scale;
                if (s.high_contrast && d.shadow_color.a > 0.0f) d.shadow_color = {0, 0, 0, std::max(d.shadow_color.a, 0.9f)};
            } else if (s.high_contrast && d.kind == DrawItem::Kind::Rect && d.color.a > 0.05f) {
                d.color.a = std::max(d.color.a, 0.92f);
                if (d.border_width > 0.0f) d.border_color.a = 1.0f;
            }
        }
    if (s.subtitles && !st.lines.empty()) {
        const math::Vec2 screen = screen_size(scene);
        const float px = s.subtitle_size * std::max(screen.y, 1.0f) / 720.0f * s.text_scale;
        const float pad = px * 0.4f, max_w = screen.x * 0.8f;
        float bottom = screen.y * 0.94f;
        // Stay above keep_clear elements in the lower part of the screen (ADR-1342). An element
        // reaching above 35% of the height would leave no room, so it is ignored.
        for (const DrawItem& d : items) {
            if (d.entity.is_null() || d.kind == DrawItem::Kind::Text || !scene.world().alive(d.entity)) continue;
            const auto* acc = scene.world().get<UiAccessibleComponent>(d.entity);
            if (!acc || !acc->keep_clear || !(d.rect.w > 0.0f && d.rect.h > 0.0f)) continue;
            const float top = d.rect.y - px * 0.3f;
            if (top >= screen.y * 0.35f && top < bottom && d.rect.y < screen.y) bottom = top;
        }
        for (auto it = st.lines.rbegin(); it != st.lines.rend(); ++it) {
            const Subtitle& line = *it;
            const bool named = s.subtitle_speaker && !line.speaker.empty();
            DrawItem t;
            t.kind = DrawItem::Kind::Text;
            t.color = {1, 1, 1, 1};
            t.font_size = px;
            t.align = TextAlign::Center;
            t.vertical_align = VerticalAlign::Middle;
            t.shadow_color = {0, 0, 0, 0.8f};
            t.shadow_offset = {0, std::max(1.0f, px * 0.06f)};
            if (named) {
                t.rich = true;
                t.text = std::format("<b><color={}>{}:</color></b> {}", hex(line.speaker_color), line.speaker, line.text);
            } else {
                t.text = line.text;
            }
            const float inner = std::max(max_w - 2 * pad, px);
            float text_w = 0.0f, text_h = 0.0f;
            if (st.measure) {
                // Real metrics (ADR-1575): the unwrapped width, then the height wrapped at the
                // box's inner width when the line does not fit on one row.
                t.wrap = false;
                t.rect = {0, 0, inner, px};
                const math::Vec2 one = st.measure(t);
                text_w = std::isfinite(one.x) ? std::max(0.0f, one.x) : 0.0f;
                text_h = std::isfinite(one.y) ? std::max(0.0f, one.y) : 0.0f;
                if (text_w > inner) {
                    t.wrap = true;
                    const math::Vec2 wrapped = st.measure(t);
                    text_w = inner;
                    text_h = std::isfinite(wrapped.y) ? std::max(0.0f, wrapped.y) : text_h;
                }
                text_w = std::ceil(text_w);
                text_h = std::max(std::ceil(text_h), px);
            } else {
                // Estimate without font metrics: ~0.52 em per character.
                const std::string shown = named ? line.speaker + ": " + line.text : line.text;
                std::size_t chars = 0; // UTF-8 characters, not bytes
                for (const char ch : shown)
                    if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) ++chars;
                text_w = 0.52f * px * static_cast<float>(chars);
                text_h = std::max(1.0f, std::ceil(text_w / inner)) * px * 1.25f;
            }
            const float w = std::min(max_w, text_w + 2 * pad), h = text_h + 2 * pad;
            const Rect box{(screen.x - w) * 0.5f, bottom - h, w, h};
            const Rect clip{0, 0, screen.x, screen.y};
            if (s.subtitle_background > 0.0f) {
                DrawItem bg;
                bg.kind = DrawItem::Kind::Rect;
                bg.rect = box;
                bg.clip = clip;
                bg.color = {0, 0, 0, s.subtitle_background};
                bg.corner_radius = px * 0.25f;
                items.push_back(std::move(bg));
            }
            t.rect = {box.x + pad, box.y + pad, std::max(0.0f, box.w - 2 * pad), std::max(0.0f, box.h - 2 * pad)};
            t.clip = clip;
            t.wrap = true;
            items.push_back(std::move(t));
            bottom = box.y - px * 0.3f;
        }
    }
    if (s.color_vision != ColorVision::None && s.color_strength > 0.0f)
        for (DrawItem& d : items) {
            const auto f = [&](math::Color c) { return filter_color(c, s.color_vision, s.color_filter, s.color_strength); };
            d.color = f(d.color);
            d.border_color = f(d.border_color);
            d.shadow_color = f(d.shadow_color);
            d.selection_color = f(d.selection_color);
        }
}

void register_accessibility_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<UiAccessibleComponent>("UiAccessible", "UI")
            .field(&UiAccessibleComponent::name, "name", {.tooltip = "Spoken name; empty uses the element's text"})
            .field(&UiAccessibleComponent::description, "description", {.tooltip = "Extra hint read after the name"})
            .field(&UiAccessibleComponent::hidden, "hidden", {.tooltip = "Decorative: never announced"})
            .field(&UiAccessibleComponent::keep_clear, "keep_clear",
                   {.tooltip = "Subtitles stay above this element while it is shown in the lower part of the screen"})
            .commit();
    });
}

} // namespace gamut::gameui
