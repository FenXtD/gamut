// SPDX-License-Identifier: Apache-2.0
#include "gamut/gameui/gameui.hpp"
#include "gamut/core/charconv.hpp"
#include "gamut/gameui/accessibility.hpp"
#include "gamut/gameui/localization.hpp"
#include "gamut/gameui/style.hpp"

#include "gamut/core/profiler.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <mutex>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace gamut::gameui {

using scene::Entity;
using scene::Scene;

Rect Rect::intersect(const Rect& o) const noexcept {
    const float x0 = std::max(x, o.x), y0 = std::max(y, o.y);
    const float x1 = std::min(x + w, o.x + o.w), y1 = std::min(y + h, o.y + o.h);
    return {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
}

namespace {

// Undo history of the text field being edited (ADR-0287). Typing and Backspace/Delete runs
// coalesce into one step each (a typed space starts a new step), so Ctrl+Z removes a word at a
// time. The history belongs to one field and is dropped when another field is edited or the
// text is changed from outside (a script, the inspector, a reload).
struct TextSnapshot {
    std::string text;
    std::size_t caret{0}, anchor{0};
};
enum class EditKind : std::uint8_t { None, Typing, Deleting, Other };
struct TextHistory {
    static constexpr std::size_t kMaxSteps = 100;
    Entity field;
    std::string last; // text after the last edit this history saw
    std::vector<TextSnapshot> undo, redo;
    EditKind last_kind{EditKind::None};
    std::size_t caret_after{0}; // caret after the last edit, to coalesce only contiguous runs
};

struct UiFrame {
    math::Vec2 screen{1280, 720};
    SafeInsets insets; // ADR-1155
    std::vector<ClickEvent> events;
    std::size_t carry_from{0}; // events.size() at the end of the last update
    std::size_t delivered{0};  // events handed to scripts since the last update
    std::vector<Entity> order; // visible elements (and canvases) in draw order
    Entity focus, capture, hovered;
    // Drag-to-scroll in progress: the view, where the pointer went down and the offset then.
    Entity drag_view;
    math::Vec2 drag_start, drag_offset;
    bool dragging{false};
    bool pointer_over{false};
    std::uint32_t modal_order{0}; // elements at or below this order ignore the pointer
    Entity editing;               // text field taking keyboard text
    std::size_t caret{0};         // byte offset into the edited text
    std::size_t anchor{0};        // other end of the selection (== caret: nothing selected)
    std::array<std::uint32_t, 4> held{}; // updates Backspace/Delete/Left/Right have been held (key repeat)
    std::uint32_t blink{0};       // updates since the last edit (caret blink phase)
    TextHistory history;          // undo / redo for the edited field (ADR-0287)
    // What the IME is composing for the edited field (drawn at the caret, not part of the text)
    // and its cursor as a byte offset into it.
    std::string composition;
    std::size_t composition_cursor{0};
    // Where the renderer drew the edited field's caret line, for the IME candidate window.
    std::optional<TextInputArea> input_area;
    // Pointer selection (ADR-0280): caret stops reported by the renderer per field, whether the
    // pointer is dragging a selection, and multi-click detection (updates, position, count).
    std::unordered_map<std::uint64_t, std::vector<CaretStop>> stops;
    bool selecting{false};
    std::size_t select_lo{0}, select_hi{0}; // word / all a double / triple click started from
    std::uint32_t tick{0}, last_press{0}, clicks_in_row{0};
    math::Vec2 last_press_at;
    Entity last_press_field;
    // Rich-text links (ADR-1458): spans the renderer drew, and the link the pointer pressed on.
    std::vector<LinkSpan> links;
    Entity link_press_text;
    std::string link_press_id;
    // Keyboard focus on a link and the link under the pointer (ADR-1461).
    LinkRef focus_link, hover_link;
    UiStats stats;
};

UiFrame& frame_of(Scene& scene) {
    if (auto* f = scene.world().resource<UiFrame>()) return *f;
    return scene.world().set_resource<UiFrame>();
}

// The renderer drew this link in the last frame (ADR-1461).
bool link_drawn(const UiFrame& f, const LinkRef& r) {
    return std::any_of(f.links.begin(), f.links.end(), [&](const LinkSpan& l) { return l.text == r.text && l.id == r.id; });
}

float canvas_scale(const UiCanvasComponent& c, math::Vec2 screen) {
    if (c.scale_mode == ScaleMode::ConstantPixelSize) return 1.0f;
    const float rw = std::max(c.reference_size.x, 1.0f), rh = std::max(c.reference_size.y, 1.0f);
    const float m = std::clamp(c.match, 0.0f, 1.0f);
    const float lw = std::log2(std::max(screen.x, 1.0f) / rw), lh = std::log2(std::max(screen.y, 1.0f) / rh);
    return std::exp2(lw + (lh - lw) * m);
}

// The element's size with its text-scale growth (ADR-1584).
math::Vec2 grown_size(const UiRectComponent& r, float text_scale) noexcept {
    math::Vec2 s = r.size;
    if (text_scale == 1.0f) return s;
    if (r.grow_with_text == TextScaleGrow::Width || r.grow_with_text == TextScaleGrow::Both) s.x *= text_scale;
    if (r.grow_with_text == TextScaleGrow::Height || r.grow_with_text == TextScaleGrow::Both) s.y *= text_scale;
    return s;
}

Rect place(const UiRectComponent& r, const Rect& parent, float scale, float text_scale = 1.0f) {
    const math::Vec2 grown = grown_size(r, text_scale);
    // Stretched axes keep their authored size offset.
    const float sx = r.anchor_min.x == r.anchor_max.x ? grown.x : r.size.x;
    const float sy = r.anchor_min.y == r.anchor_max.y ? grown.y : r.size.y;
    const auto axis = [scale](float p0, float span, float amin, float amax, float pivot, float pos, float size, float& out_p,
                              float& out_s) {
        const float a0 = p0 + span * amin, a1 = p0 + span * amax;
        out_s = std::max(0.0f, (a1 - a0) + size * scale);
        const float pivot_point = a0 + (a1 - a0) * pivot + pos * scale;
        out_p = pivot_point - pivot * out_s;
    };
    Rect out;
    axis(parent.x, parent.w, r.anchor_min.x, r.anchor_max.x, r.pivot.x, r.position.x, sx, out.x, out.w);
    axis(parent.y, parent.h, r.anchor_min.y, r.anchor_max.y, r.pivot.y, r.position.y, sy, out.y, out.h);
    return out;
}

struct Walker {
    Scene& scene;
    UiFrame& frame;
    Entity canvas;
    float scale{1};
    std::uint32_t next_order{1};
    float text_scale{1}; // accessibility text scale for grow_with_text (ADR-1584)

    template <class Fn>
    void for_children(Entity e, Fn&& fn) {
        const auto* h = scene.world().get<scene::Hierarchy>(e);
        for (Entity c = h ? h->first_child : Entity{}; !c.is_null();) {
            const auto* ch = scene.world().get<scene::Hierarchy>(c);
            const Entity next = ch ? ch->next_sibling : Entity{};
            fn(c);
            c = next;
        }
    }

    // Layout recurses once per level; elements nested deeper than this are not laid out, drawn or
    // hit-tested, instead of overflowing the stack on a pathological scene (ADR-1328).
    static constexpr std::uint32_t kMaxDepth = 256;
    std::uint32_t nest{0};
    struct Nest {
        std::uint32_t& n;
        explicit Nest(std::uint32_t& v) : n(++v) {}
        ~Nest() { --n; }
        Nest(const Nest&) = delete;
        Nest& operator=(const Nest&) = delete;
    };

    // Lays out the element children of `parent` (with resolved rect `pr`).
    void children(Entity parent, const Rect& pr, const Rect& clip, bool visible, float opacity) {
        if (nest >= kMaxDepth) return;
        const Nest guard(nest);
        ecs::World& w = scene.world();
        const auto* lay = w.get<UiLayoutComponent>(parent);
        float cursor = lay ? lay->padding * scale : 0.0f;
        for_children(parent, [&](Entity c) {
            if (w.has<UiCanvasComponent>(c)) return; // nested canvases are their own roots
            const auto* r = w.get<UiRectComponent>(c);
            if (!r) { // grouping entity without a rect: transparent
                children(c, pr, clip, visible, opacity);
                return;
            }
            Rect rect;
            if (lay && r->visible) {
                const float pad = lay->padding * scale;
                const bool vertical = lay->direction == LayoutDirection::Vertical;
                const math::Vec2 grown = grown_size(*r, text_scale);
                const float main = (vertical ? grown.y : grown.x) * scale;
                const float cross_span = (vertical ? pr.w : pr.h) - 2 * pad;
                float cross = (vertical ? grown.x : grown.y) * scale, cross_pos = pad;
                switch (lay->align) {
                case LayoutAlign::Stretch: cross = std::max(0.0f, cross_span); break;
                case LayoutAlign::Start: break;
                case LayoutAlign::Center: cross_pos = pad + (cross_span - cross) * 0.5f; break;
                case LayoutAlign::End: cross_pos = pad + cross_span - cross; break;
                }
                if (vertical) rect = {pr.x + cross_pos, pr.y + cursor, cross, main};
                else rect = {pr.x + cursor, pr.y + cross_pos, main, cross};
                cursor += main + lay->spacing * scale;
            } else {
                rect = place(*r, pr, scale, text_scale);
            }
            auto& st = *w.get<UiStateComponent>(c); // added up front by layout(): no structural changes here
            st.rect = rect;
            st.clip = clip;
            st.scale = scale;
            st.canvas = canvas;
            st.visible = visible && r->visible;
            st.opacity = opacity * std::clamp(r->opacity, 0.0f, 1.0f);
            ++frame.stats.elements;
            if (st.visible) {
                st.order = next_order++;
                frame.order.push_back(c);
                ++frame.stats.visible;
                if (w.has<UiButtonComponent>(c)) ++frame.stats.buttons;
                if (w.has<UiSliderComponent>(c) || w.has<UiToggleComponent>(c) || w.has<UiTextInputComponent>(c)) ++frame.stats.widgets;
            } else {
                st.order = 0;
            }
            if (auto* sc = w.get<UiScrollComponent>(c)) {
                scroll_view(c, *sc, st, rect, clip);
                return;
            }
            const Rect child_clip = r->clip_children ? clip.intersect(rect) : clip;
            children(c, rect, child_clip, st.visible, st.opacity);
        });
    }

    void scroll_view(Entity view, UiScrollComponent& sc, UiStateComponent& st, const Rect& rect, const Rect& clip) {
        ecs::World& w = scene.world();
        const Rect child_clip = clip.intersect(rect);
        const math::Vec2 used{sc.horizontal ? std::max(0.0f, sc.offset.x) : 0.0f, sc.vertical ? std::max(0.0f, sc.offset.y) : 0.0f};
        const Rect content{rect.x - used.x * scale, rect.y - used.y * scale, rect.w, rect.h};
        const std::size_t first = frame.order.size();
        children(view, content, child_clip, st.visible, st.opacity);
        // Content extent: the visible descendants' bounding box from the content origin.
        float extent_r = content.x, extent_b = content.y;
        for (std::size_t i = first; i < frame.order.size(); ++i) {
            const auto* ds = w.get<UiStateComponent>(frame.order[i]);
            extent_r = std::max(extent_r, ds->rect.x + ds->rect.w);
            extent_b = std::max(extent_b, ds->rect.y + ds->rect.h);
        }
        if (const auto* lay = w.get<UiLayoutComponent>(view)) {
            extent_r += lay->padding * scale;
            extent_b += lay->padding * scale;
        }
        const float s = std::max(scale, 1e-6f);
        st.scroll_max = {sc.horizontal ? std::max(0.0f, (extent_r - content.x) - rect.w) / s : 0.0f,
                         sc.vertical ? std::max(0.0f, (extent_b - content.y) - rect.h) / s : 0.0f};
        const math::Vec2 clamped{std::clamp(used.x, 0.0f, st.scroll_max.x), std::clamp(used.y, 0.0f, st.scroll_max.y)};
        if (sc.horizontal) sc.offset.x = clamped.x;
        if (sc.vertical) sc.offset.y = clamped.y;
        if (clamped.x != used.x || clamped.y != used.y) // content shrank or offset overshot: move it back now
            shift(view, (used.x - clamped.x) * scale, (used.y - clamped.y) * scale, child_clip);
    }

    // Moves the laid-out descendants of `e` by (dx, dy) pixels; clips inside them follow.
    void shift(Entity e, float dx, float dy, const Rect& view_clip) {
        if (nest >= kMaxDepth) return; // shift starts inside children(), so it shares the budget
        const Nest guard(nest);
        for_children(e, [&](Entity c) {
            if (scene.world().has<UiCanvasComponent>(c)) return;
            if (auto* ds = scene.world().get<UiStateComponent>(c)) {
                ds->rect.x += dx;
                ds->rect.y += dy;
                if (ds->clip.x != view_clip.x || ds->clip.y != view_clip.y || ds->clip.w != view_clip.w || ds->clip.h != view_clip.h) {
                    ds->clip.x += dx;
                    ds->clip.y += dy;
                    ds->clip = ds->clip.intersect(view_clip);
                }
            }
            shift(c, dx, dy, view_clip);
        });
    }
};

// Buttons, toggles, sliders and text fields take the pointer and keyboard focus.
bool widget_enabled(const ecs::World& w, Entity e) {
    if (const auto* b = w.get<UiButtonComponent>(e)) return b->interactable;
    if (const auto* t = w.get<UiToggleComponent>(e)) return t->interactable;
    if (const auto* sl = w.get<UiSliderComponent>(e)) return sl->interactable;
    if (const auto* ti = w.get<UiTextInputComponent>(e)) return ti->interactable;
    return false;
}

bool is_interactable(Scene& scene, Entity e) {
    const auto* st = scene.world().get<UiStateComponent>(e);
    return st && st->visible && st->opacity > 0.0f && widget_enabled(scene.world(), e);
}

void emit(Scene& scene, Entity e, const std::string& action, UiEventKind kind, float value = 0, std::string text = {}) {
    frame_of(scene).events.push_back({e, action, kind, value, std::move(text)});
}

float snap(const UiSliderComponent& sl, float v) {
    const float lo = std::min(sl.min_value, sl.max_value), hi = std::max(sl.min_value, sl.max_value);
    if (sl.step > 0) v = sl.min_value + std::round((v - sl.min_value) / sl.step) * sl.step;
    return std::clamp(v, lo, hi);
}

bool set_slider(Scene& scene, Entity e, float v) {
    auto* sl = scene.world().get<UiSliderComponent>(e);
    if (!sl) return false;
    v = snap(*sl, v);
    if (v == sl->value) return false;
    sl->value = v;
    emit(scene, e, sl->action, UiEventKind::Changed, v);
    return true;
}

// Slider value under pointer `p` (pixels): the handle centre follows the pointer.
float slider_at(const UiSliderComponent& sl, const UiStateComponent& st, math::Vec2 p) {
    const float hs = sl.handle_size * st.scale;
    float t;
    if (sl.vertical) t = 1.0f - (p.y - st.rect.y - hs * 0.5f) / std::max(st.rect.h - hs, 1.0f);
    else t = (p.x - st.rect.x - hs * 0.5f) / std::max(st.rect.w - hs, 1.0f);
    return sl.min_value + std::clamp(t, 0.0f, 1.0f) * (sl.max_value - sl.min_value);
}

std::size_t codepoints(std::string_view s) {
    std::size_t n = 0;
    for (const char c : s) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    return n;
}

bool is_cont(char ch) { return (static_cast<unsigned char>(ch) & 0xC0) == 0x80; }

// Word characters for Ctrl+Left/Right and Ctrl+Backspace: ASCII letters, digits, '_' and every
// non-ASCII code point (so words in other scripts move as a unit).
bool word_byte(char ch) {
    const auto u = static_cast<unsigned char>(ch);
    return u >= 0x80 || std::isalnum(u) != 0 || ch == '_';
}

std::size_t prev_cp(std::string_view t, std::size_t p) {
    if (p == 0) return 0;
    --p;
    while (p > 0 && is_cont(t[p])) --p;
    return p;
}

std::size_t next_cp(std::string_view t, std::size_t p) {
    if (p >= t.size()) return t.size();
    ++p;
    while (p < t.size() && is_cont(t[p])) ++p;
    return p;
}

std::size_t prev_word(std::string_view t, std::size_t p) {
    while (p > 0 && !word_byte(t[prev_cp(t, p)])) p = prev_cp(t, p);
    while (p > 0 && word_byte(t[prev_cp(t, p)])) p = prev_cp(t, p);
    return p;
}

std::size_t next_word(std::string_view t, std::size_t p) {
    while (p < t.size() && !word_byte(t[p])) p = next_cp(t, p);
    while (p < t.size() && word_byte(t[p])) p = next_cp(t, p);
    return p;
}

std::size_t snap_cp(std::string_view t, std::size_t p) {
    p = std::min(p, t.size());
    while (p > 0 && p < t.size() && is_cont(t[p])) --p;
    return p;
}

// Up to `room` code points of `s`, dropping control characters (pasted newlines and tabs become
// spaces so multi-line clipboard text lands on the single line) and malformed sequences.
std::string sanitize(std::string_view s, std::size_t room) {
    std::string out;
    std::size_t n = 0;
    for (std::size_t i = 0; i < s.size() && n < room;) {
        const auto lead = static_cast<unsigned char>(s[i]);
        // Well-formed UTF-8 only (Unicode Table 3-7, ADR-1394): no overlong forms, encoded
        // surrogates, code points above U+10FFFF or truncated sequences. A bad byte is dropped on
        // its own so the text after it survives.
        std::size_t len = 1;
        unsigned char lo = 0x80, hi = 0xBF; // allowed range of the second byte
        if (lead < 0x80) len = 1;
        else if (lead >= 0xC2 && lead <= 0xDF) len = 2;
        else if (lead >= 0xE0 && lead <= 0xEF) {
            len = 3;
            if (lead == 0xE0) lo = 0xA0;
            if (lead == 0xED) hi = 0x9F;
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            len = 4;
            if (lead == 0xF0) lo = 0x90;
            if (lead == 0xF4) hi = 0x8F;
        } else { // continuation byte, C0, C1 or F5-FF
            ++i;
            continue;
        }
        bool ok = i + len <= s.size();
        if (ok && len > 1) {
            const auto b1 = static_cast<unsigned char>(s[i + 1]);
            ok = b1 >= lo && b1 <= hi;
            for (std::size_t k = 2; k < len; ++k) ok = ok && is_cont(s[i + k]);
        }
        if (!ok) {
            ++i;
            continue;
        }
        if (lead == '\r' && i + 1 < s.size() && s[i + 1] == '\n') {
            ++i; // CRLF is one break
            continue;
        }
        if (lead == '\n' || lead == '\r' || lead == '\t') out += ' ', ++n;
        else if (lead >= 0x20 && lead != 0x7F) out.append(s.substr(i, len)), ++n;
        i += len;
    }
    return out;
}

// Key repeat for held editing keys: a press fires at once, then after kRepeatDelay updates (half a
// second at 60 Hz) it fires every kRepeatEvery updates, like an OS text box.
constexpr std::uint32_t kRepeatDelay = 30, kRepeatEvery = 3;

// Applies this frame's typing to the edited field.
void edit_text(Scene& scene, UiFrame& f, const gameplay::InputSource& in) {
    auto* ti = scene.world().get<UiTextInputComponent>(f.editing);
    if (!ti) return;
    std::string& t = ti->text;
    std::size_t& c = f.caret;
    std::size_t& a = f.anchor;
    c = snap_cp(t, c);
    a = snap_cp(t, a);
    bool changed = false, moved = false;
    const bool ctrl = in.key_down("LeftCtrl") || in.key_down("RightCtrl") || in.key_down("LeftSuper") ||
                      in.key_down("RightSuper"); // Super is Cmd on macOS
    const bool shift = in.key_down("LeftShift") || in.key_down("RightShift");
    static constexpr std::array<std::string_view, 4> kRepeat{"Backspace", "Delete", "Left", "Right"};
    std::array<bool, 4> fire{};
    for (std::size_t k = 0; k < kRepeat.size(); ++k) {
        if (!in.key_down(kRepeat[k]) && !in.key_pressed(kRepeat[k])) {
            f.held[k] = 0;
            continue;
        }
        const std::uint32_t h = in.key_pressed(kRepeat[k]) ? 0 : f.held[k] + 1;
        f.held[k] = h;
        fire[k] = h == 0 || (h >= kRepeatDelay && (h - kRepeatDelay) % kRepeatEvery == 0);
    }
    TextHistory& hist = f.history;
    if (hist.field != f.editing || hist.last != t) { // another field, or the text changed from outside
        hist.field = f.editing;
        hist.last = t;
        hist.undo.clear();
        hist.redo.clear();
        hist.last_kind = EditKind::None;
    }
    const TextSnapshot before{t, c, a};
    bool typed = false, other_edit = false;
    const auto sel_lo = [&] { return std::min(a, c); };
    const auto sel_hi = [&] { return std::max(a, c); };
    const auto erase_selection = [&] {
        if (a == c) return false;
        const std::size_t lo = sel_lo();
        t.erase(lo, sel_hi() - lo);
        c = a = lo;
        return true;
    };
    const auto insert = [&](std::string_view raw) {
        const std::size_t sel = codepoints(std::string_view(t).substr(sel_lo(), sel_hi() - sel_lo()));
        const std::size_t have = codepoints(t) - sel;
        const std::string add = sanitize(raw, ti->max_length > have ? ti->max_length - have : 0);
        if (add.empty()) return;
        if (erase_selection()) other_edit = true;
        t.insert(c, add);
        c += add.size();
        a = c;
        changed = true;
    };
    // Typed text is taken even with Ctrl held: AltGr arrives as Ctrl+Alt on Windows, and the platform
    // sends no text for Ctrl+letter shortcuts.
    const std::string_view typed_text = in.text_input();
    insert(typed_text);
    typed = changed;
    // While an IME composes, its keys (Backspace in the reading, arrows through the candidates,
    // Enter to convert, Escape to cancel) belong to it, not to the field.
    const bool composing = !in.text_composition().empty();
    f.composition = ti->password ? std::string{} : std::string(in.text_composition());
    f.composition_cursor = std::min(in.text_composition_cursor(), f.composition.size());
    if (composing) {
        fire = {};
        f.blink = 0;
    }
    // Undo (Ctrl+Z) and redo (Ctrl+Y, Ctrl+Shift+Z) restore text, caret and selection.
    bool restored = false;
    if (ctrl && !changed && !composing) {
        const bool redo = in.key_pressed("Y") || (shift && in.key_pressed("Z"));
        const bool undo = !redo && in.key_pressed("Z");
        auto& from = undo ? hist.undo : hist.redo;
        auto& to = undo ? hist.redo : hist.undo;
        if ((undo || redo) && !from.empty()) {
            to.push_back({t, c, a});
            t = std::move(from.back().text);
            c = from.back().caret;
            a = from.back().anchor;
            from.pop_back();
            hist.last_kind = EditKind::None;
            changed = restored = true;
        }
    }
    if (ctrl && !restored && !composing) {
        // Clipboard and select-all. Password fields never copy their text out.
        if (in.key_pressed("A")) a = 0, c = t.size(), moved = true;
        if ((in.key_pressed("C") || in.key_pressed("X")) && a != c && !ti->password)
            in.set_clipboard_text(std::string_view(t).substr(sel_lo(), sel_hi() - sel_lo()));
        if (in.key_pressed("X") && !ti->password && erase_selection()) changed = other_edit = true;
        if (in.key_pressed("V")) {
            const bool had = changed;
            changed = false;
            insert(in.clipboard_text());
            other_edit |= changed;
            changed |= had;
        }
    }
    if (restored) fire = {};
    bool deleted = false, deleted_selection = false;
    if (fire[0]) { // Backspace: the selection, else the code point (word with Ctrl) before the caret
        if (erase_selection()) {
            changed = deleted_selection = true;
        } else if (c > 0) {
            const std::size_t p = ctrl ? prev_word(t, c) : prev_cp(t, c);
            t.erase(p, c - p);
            c = a = p;
            changed = deleted = true;
        }
    }
    if (fire[1]) { // Delete: the selection, else the code point (word with Ctrl) after the caret
        if (erase_selection()) {
            changed = deleted_selection = true;
        } else if (c < t.size()) {
            t.erase(c, (ctrl ? next_word(t, c) : next_cp(t, c)) - c);
            a = c;
            changed = deleted = true;
        }
    }
    const auto move_to = [&](std::size_t p) {
        c = p;
        if (!shift) a = c;
        moved = true;
    };
    if (fire[2]) { // Left: collapse a selection to its start, else step (a word with Ctrl)
        if (!shift && a != c) move_to(sel_lo());
        else move_to(ctrl ? prev_word(t, c) : prev_cp(t, c));
    }
    if (fire[3]) {
        if (!shift && a != c) move_to(sel_hi());
        else move_to(ctrl ? next_word(t, c) : next_cp(t, c));
    }
    if (!composing && in.key_pressed("Home")) move_to(0);
    if (!composing && in.key_pressed("End")) move_to(t.size());
    if (changed && !restored) {
        // One kind of edit per step: plain typing, or single-character Backspace/Delete. Word
        // deletes (Ctrl), selection replacement, cut and paste are steps of their own.
        EditKind kind = EditKind::Other;
        const bool plain = !other_edit && !deleted_selection;
        if (plain && typed && !deleted) kind = EditKind::Typing;
        else if (plain && !typed && deleted && !ctrl) kind = EditKind::Deleting;
        const bool starts_word = kind == EditKind::Typing && !typed_text.empty() && typed_text.front() == ' ';
        const bool coalesce = kind != EditKind::Other && kind == hist.last_kind && before.caret == hist.caret_after && !starts_word;
        if (!coalesce) {
            if (hist.undo.size() >= TextHistory::kMaxSteps) hist.undo.erase(hist.undo.begin());
            hist.undo.push_back(before);
        }
        hist.redo.clear();
        hist.last_kind = kind;
        hist.caret_after = c;
    } else if (moved && !changed) {
        hist.last_kind = EditKind::None; // moving the caret ends a typing or deleting run
    }
    if (changed) hist.last = t;
    if (changed || moved) f.blink = 0;
    const Entity field = f.editing;
    if (changed) emit(scene, field, ti->action, UiEventKind::Changed, 0, t);
    if (composing) return;
    if (in.key_pressed("Enter")) {
        emit(scene, field, ti->action, UiEventKind::Submitted, 0, t);
        f.editing = {};
    } else if (in.key_pressed("Escape")) {
        f.editing = {};
    }
}

bool parse_color_name(std::string_view n, math::Color& out) {
    if (n.size() >= 2 && (n.front() == '"' || n.front() == '\'') && n.back() == n.front()) n = n.substr(1, n.size() - 2);
    return parse_style_color(n, out); // #rgb.. #rrggbbaa, rgb()/rgba() and the named colours (ADR-2513)
}

template <class Pred>
Entity pick_where(Scene& scene, const UiFrame& f, math::Vec2 p, Pred&& pred) {
    for (auto it = f.order.rbegin(); it != f.order.rend(); ++it) {
        const auto* st = scene.world().get<UiStateComponent>(*it);
        if (!st || !st->visible || st->order <= f.modal_order) continue;
        if (!st->rect.contains(p) || !st->clip.contains(p)) continue;
        if (pred(*it)) return *it;
    }
    return {};
}

bool is_text_field(Scene& scene, Entity e) {
    return !e.is_null() && scene.world().has<UiTextInputComponent>(e) && !scene.world().has<UiButtonComponent>(e);
}

// Byte offset into `text` of drawn offset `drawn` (password fields draw one '*' per code point).
std::size_t real_offset(const UiTextInputComponent& ti, std::size_t drawn) {
    if (!ti.password) return snap_cp(ti.text, drawn);
    std::size_t p = 0;
    for (std::size_t i = 0; i < drawn && p < ti.text.size(); ++i) p = next_cp(ti.text, p);
    return p;
}

std::size_t caret_from_stops(const UiFrame& f, const UiTextInputComponent& ti, Entity field, math::Vec2 p) {
    const auto it = f.stops.find(field.bits());
    if (it == f.stops.end() || it->second.empty() || ti.text.empty()) return ti.text.size();
    // The line under the pointer (clamped to the first / last), then the nearest caret on it.
    const std::vector<CaretStop>& stops = it->second;
    float line_y0 = stops.front().y0;
    float best_dy = std::numeric_limits<float>::max();
    for (const CaretStop& c : stops) {
        const float dy = p.y < c.y0 ? c.y0 - p.y : p.y >= c.y1 ? p.y - c.y1 : 0.0f;
        if (dy < best_dy) best_dy = dy, line_y0 = c.y0;
    }
    std::size_t best = ti.text.size();
    float best_dx = std::numeric_limits<float>::max();
    for (const CaretStop& c : stops) {
        if (c.y0 != line_y0) continue;
        const float dx = std::abs(c.x - p.x);
        if (dx < best_dx) best_dx = dx, best = c.offset;
    }
    return real_offset(ti, best);
}

// Word around byte offset `p` for double-click: a run of word characters, or of other characters.
std::pair<std::size_t, std::size_t> word_at(std::string_view t, std::size_t p) {
    if (t.empty()) return {0, 0};
    p = std::min(snap_cp(t, p), t.size());
    const std::size_t probe = p < t.size() ? p : prev_cp(t, p);
    const bool word = word_byte(t[probe]);
    std::size_t a = probe, b = next_cp(t, probe);
    while (a > 0 && word_byte(t[prev_cp(t, a)]) == word) a = prev_cp(t, a);
    while (b < t.size() && word_byte(t[b]) == word) b = next_cp(t, b);
    return {a, b};
}

// Mouse press on a text field: start editing, place the caret under the pointer (Shift extends
// the selection), double-click selects a word and triple-click the whole text; holding the button
// drags the selection (drag_text_selection).
void press_text_field(Scene& scene, UiFrame& f, const gameplay::InputSource& in, Entity field, math::Vec2 p) {
    constexpr std::uint32_t kMultiClickUpdates = 30; // half a second at 60 updates per second
    constexpr float kMultiClickSlop = 6.0f;          // pixels the pointer may move between clicks
    const bool was_editing = f.editing == field;
    if (!begin_editing(scene, field)) return;
    const auto* ti = scene.world().get<UiTextInputComponent>(field);
    const float dx = p.x - f.last_press_at.x, dy = p.y - f.last_press_at.y;
    const bool again = f.last_press_field == field && f.tick - f.last_press <= kMultiClickUpdates &&
                       dx * dx + dy * dy <= kMultiClickSlop * kMultiClickSlop;
    f.clicks_in_row = again ? f.clicks_in_row % 3 + 1 : 1;
    f.last_press = f.tick;
    f.last_press_at = p;
    f.last_press_field = field;
    const std::size_t at = caret_from_stops(f, *ti, field, p);
    const bool shift = in.key_down("LeftShift") || in.key_down("RightShift");
    if (f.clicks_in_row == 3) {
        f.select_lo = 0, f.select_hi = ti->text.size();
    } else if (f.clicks_in_row == 2 && !ti->password) {
        std::tie(f.select_lo, f.select_hi) = word_at(ti->text, at);
    } else {
        f.select_lo = f.select_hi = at;
        if (!(shift && was_editing)) f.anchor = at;
    }
    if (f.clicks_in_row >= 2 && !ti->password) {
        f.anchor = f.select_lo;
        f.caret = f.select_hi;
    } else if (f.clicks_in_row == 3) {
        f.anchor = 0;
        f.caret = ti->text.size();
    } else {
        f.caret = at;
    }
    f.selecting = true;
    f.blink = 0;
}

// Pointer held after a press: extend the selection to the caret under the pointer. After a
// double / triple click the selection grows from the word / text it started with.
void drag_text_selection(Scene& scene, UiFrame& f, math::Vec2 p) {
    const auto* ti = scene.world().get<UiTextInputComponent>(f.editing);
    if (!ti) return;
    const std::size_t at = caret_from_stops(f, *ti, f.editing, p);
    if (f.clicks_in_row == 3) return; // everything is already selected
    if (f.select_lo != f.select_hi) {
        if (at < f.select_lo) f.anchor = f.select_hi, f.caret = at;
        else if (at > f.select_hi) f.anchor = f.select_lo, f.caret = at;
        else f.anchor = f.select_lo, f.caret = f.select_hi;
    } else if (at != f.caret) {
        f.caret = at;
    } else {
        return;
    }
    f.blink = 0;
}

bool blocks_pointer(Scene& scene, Entity e) {
    const ecs::World& w = scene.world();
    return w.has<UiPanelComponent>(e) || w.has<UiImageComponent>(e) || w.has<UiButtonComponent>(e) || w.has<UiSliderComponent>(e) ||
           w.has<UiToggleComponent>(e) || w.has<UiTextInputComponent>(e) || w.has<UiProgressBarComponent>(e);
}

bool scrollable(Scene& scene, Entity e) {
    const auto* sc = scene.world().get<UiScrollComponent>(e);
    const auto* st = scene.world().get<UiStateComponent>(e);
    return sc && st && (st->scroll_max.x > 0 || st->scroll_max.y > 0);
}

bool set_offset(Scene& scene, Entity view, math::Vec2 offset) {
    auto* sc = scene.world().get<UiScrollComponent>(view);
    const auto* st = scene.world().get<UiStateComponent>(view);
    if (!sc || !st) return false;
    const math::Vec2 o{sc->horizontal ? std::clamp(offset.x, 0.0f, st->scroll_max.x) : sc->offset.x,
                       sc->vertical ? std::clamp(offset.y, 0.0f, st->scroll_max.y) : sc->offset.y};
    if (o.x == sc->offset.x && o.y == sc->offset.y) return false;
    sc->offset = o;
    return true;
}

// Mouse wheel over a scroll view and drag-to-scroll. Returns true when an offset changed.
bool scroll_input(Scene& scene, UiFrame& f, const gameplay::InputSource& in, math::Vec2 p) {
    ecs::World& w = scene.world();
    bool changed = false;
    if (const float wheel = in.mouse_wheel(); wheel != 0) {
        const Entity v = pick_where(scene, f, p, [&](Entity e) { return scrollable(scene, e); });
        if (const auto* sc = v.is_null() ? nullptr : w.get<UiScrollComponent>(v)) {
            const math::Vec2 o = sc->offset;
            const bool vertical = sc->vertical && w.get<UiStateComponent>(v)->scroll_max.y > 0;
            changed = set_offset(scene, v, vertical ? math::Vec2{o.x, o.y - wheel * sc->wheel_step}
                                                    : math::Vec2{o.x - wheel * sc->wheel_step, o.y});
        }
    }
    if (in.mouse_pressed(0) && !w.has<UiSliderComponent>(f.capture)) {
        f.drag_view = pick_where(scene, f, p, [&](Entity e) {
            const auto* sc = w.get<UiScrollComponent>(e);
            return sc && sc->drag_to_scroll && scrollable(scene, e);
        });
        f.dragging = false;
        f.drag_start = p;
        if (const auto* sc = f.drag_view.is_null() ? nullptr : w.get<UiScrollComponent>(f.drag_view)) f.drag_offset = sc->offset;
    }
    if (!f.drag_view.is_null()) {
        const auto* st = w.get<UiStateComponent>(f.drag_view);
        if (!in.mouse_down(0) || !st || !w.has<UiScrollComponent>(f.drag_view)) {
            f.drag_view = {};
            f.dragging = false;
        } else {
            const math::Vec2 d{p.x - f.drag_start.x, p.y - f.drag_start.y};
            constexpr float kDragThreshold = 8.0f; // pixels before a press becomes a drag
            if (!f.dragging && d.x * d.x + d.y * d.y > kDragThreshold * kDragThreshold) {
                f.dragging = true;
                f.capture = {}; // the press started a drag, not a click
            }
            if (f.dragging) {
                const float s = std::max(st->scale, 1e-6f);
                changed = set_offset(scene, f.drag_view, {f.drag_offset.x - d.x / s, f.drag_offset.y - d.y / s}) || changed;
            }
        }
    }
    return changed;
}

// Scrolls the innermost scroll view around `e` so `e` is fully visible (when it fits).
bool scroll_into_view(Scene& scene, Entity e) {
    ecs::World& w = scene.world();
    const auto* target = w.get<UiStateComponent>(e);
    if (!target) return false;
    for (Entity a = scene.parent(e); !a.is_null(); a = scene.parent(a)) {
        if (w.has<UiCanvasComponent>(a)) return false;
        const auto* sc = w.get<UiScrollComponent>(a);
        const auto* st = w.get<UiStateComponent>(a);
        if (!sc || !st) continue;
        const float s = std::max(st->scale, 1e-6f);
        math::Vec2 o = sc->offset;
        const Rect& v = st->rect;
        const Rect& t = target->rect;
        if (sc->vertical) {
            if (t.y < v.y) o.y -= (v.y - t.y) / s;
            else if (t.y + t.h > v.y + v.h) o.y += std::min(t.y + t.h - (v.y + v.h), t.y - v.y) / s;
        }
        if (sc->horizontal) {
            if (t.x < v.x) o.x -= (v.x - t.x) / s;
            else if (t.x + t.w > v.x + v.w) o.x += std::min(t.x + t.w - (v.x + v.w), t.x - v.x) / s;
        }
        return set_offset(scene, a, o);
    }
    return false;
}

math::Color with_opacity(math::Color c, float opacity) {
    c.a *= opacity;
    return c;
}

} // namespace

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        register_accessibility_components();
        register_style_components();
        scene::Schema<UiCanvasComponent>("UiCanvas", "UI")
            .field(&UiCanvasComponent::visible, "visible")
            .enumeration(&UiCanvasComponent::scale_mode, "scale_mode", {"constant_pixel_size", "scale_with_screen"})
            .field(&UiCanvasComponent::reference_size, "reference_size", {.min = 1, .max = 16384, .speed = 1, .tooltip = "Resolution the UI is authored at"})
            .field(&UiCanvasComponent::match, "match", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "0 = scale with width, 1 = with height"})
            .field(&UiCanvasComponent::sort_order, "sort_order", {.min = -1000, .max = 1000, .tooltip = "Higher draws on top"})
            .field(&UiCanvasComponent::keyboard_navigation, "keyboard_navigation", {.tooltip = "Up/Down (W/S) move focus, Enter/Space click"})
            .field(&UiCanvasComponent::blocks_input, "blocks_input", {.tooltip = "Modal: the pointer is always over UI"})
            .field(&UiCanvasComponent::use_safe_area, "use_safe_area",
                   {.tooltip = "Keep elements inside the safe area: clear of notches, rounded corners and the home indicator"})
            .field(&UiCanvasComponent::style_sheet, "style_sheet", {.tooltip = "Style sheet under assets/ (.vstyle) that themes the canvas's elements"})
            .commit();
        scene::Schema<UiRectComponent>("UiRect", "UI")
            .field(&UiRectComponent::anchor_min, "anchor_min", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Fraction of the parent (0,0 = top-left)"})
            .field(&UiRectComponent::anchor_max, "anchor_max", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&UiRectComponent::pivot, "pivot", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&UiRectComponent::position, "position", {.speed = 1, .tooltip = "Canvas units, +Y down"})
            .field(&UiRectComponent::size, "size", {.speed = 1, .tooltip = "Canvas units; added to the span on stretched axes"})
            .field(&UiRectComponent::visible, "visible")
            .field(&UiRectComponent::opacity, "opacity", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&UiRectComponent::clip_children, "clip_children")
            .enumeration(&UiRectComponent::grow_with_text, "grow_with_text", {"none", "height", "width", "both"},
                         {.tooltip = "Fixed-size axes that grow with the player's accessibility text scale"})
            .commit();
        scene::Schema<UiPanelComponent>("UiPanel", "UI")
            .field(&UiPanelComponent::color, "color")
            .field(&UiPanelComponent::corner_radius, "corner_radius", {.min = 0, .max = 1000, .speed = 0.5f})
            .field(&UiPanelComponent::border_color, "border_color")
            .field(&UiPanelComponent::border_width, "border_width", {.min = 0, .max = 100, .speed = 0.1f})
            .commit();
        scene::Schema<UiImageComponent>("UiImage", "UI")
            .field(&UiImageComponent::texture, "texture", {.hint = "texture"})
            .field(&UiImageComponent::tint, "tint")
            .field(&UiImageComponent::preserve_aspect, "preserve_aspect")
            .field(&UiImageComponent::corner_radius, "corner_radius", {.min = 0, .max = 1000, .speed = 0.5f})
            .commit();
        scene::Schema<UiTextComponent>("UiText", "UI")
            .field(&UiTextComponent::text, "text")
            .field(&UiTextComponent::key, "key", {.tooltip = "Localization key (assets/localization/<locale>.vstrings); empty = show text"})
            .enumeration(&UiTextComponent::plural, "plural", {"none", "cardinal", "ordinal", "range", "select"},
                         {.tooltip = "Pick the key's form: plural for count (cardinal: 3 coins, ordinal: 3rd) filling {count}, "
                                     "a plural range for count..count_end filling {start} and {end}, or select for choice"})
            .field(&UiTextComponent::count, "count", {.speed = 1.0f, .tooltip = "Number for the plural form and {count}; the range start ({start})"})
            .field(&UiTextComponent::count_end, "count_end", {.speed = 1.0f, .tooltip = "Range mode: the range end ({end})"})
            .field(&UiTextComponent::choice, "choice", {.tooltip = "Select mode: picks key.<choice>, then key.other (e.g. female, male, other)"})
            .field(&UiTextComponent::params, "params", {.tooltip = "Placeholders for the key's text: name=value; other=value (\\; for a literal ;)"})
            .field(&UiTextComponent::font_size, "font_size", {.min = 1, .max = 1000, .speed = 0.5f})
            .field(&UiTextComponent::color, "color")
            .enumeration(&UiTextComponent::align, "align", {"left", "center", "right"})
            .enumeration(&UiTextComponent::vertical_align, "vertical_align", {"top", "middle", "bottom"})
            .field(&UiTextComponent::wrap, "wrap")
            .field(&UiTextComponent::bold, "bold", {.tooltip = "Built-in font only"})
            .field(&UiTextComponent::shadow_color, "shadow_color")
            .field(&UiTextComponent::shadow_offset, "shadow_offset", {.speed = 0.25f})
            .field(&UiTextComponent::font, "font", {.tooltip = "Font asset path under assets/ (.ttf/.otf); empty = built-in"})
            .field(&UiTextComponent::rich, "rich", {.tooltip = "Markup: <b>bold</b>, <i>italic</i>, <u>underline</u>, <s>strike</s>, <color=#ff8800>colour</color>, <link=id>clickable</link> (on_link_clicked)"})
            .field(&UiTextComponent::link_hover, "link_hover", {.label = "Link Hover", .tooltip = "Fill behind a <link> while the pointer is over it; alpha 0 = none"})
            .enumeration(&UiTextComponent::direction, "direction", {"auto", "ltr", "rtl"})
            .commit();
        scene::Schema<UiButtonComponent>("UiButton", "UI")
            .field(&UiButtonComponent::interactable, "interactable")
            .field(&UiButtonComponent::action, "action", {.tooltip = "Passed to on_click(button, action)"})
            .field(&UiButtonComponent::normal, "normal")
            .field(&UiButtonComponent::hovered, "hovered")
            .field(&UiButtonComponent::pressed, "pressed")
            .field(&UiButtonComponent::disabled, "disabled")
            .commit();
        scene::Schema<UiScrollComponent>("UiScroll", "UI")
            .field(&UiScrollComponent::vertical, "vertical")
            .field(&UiScrollComponent::horizontal, "horizontal")
            .field(&UiScrollComponent::offset, "offset", {.min = 0, .speed = 1, .tooltip = "Canvas units scrolled; clamped to the content"})
            .field(&UiScrollComponent::wheel_step, "wheel_step", {.min = 0, .max = 10000, .speed = 1, .tooltip = "Canvas units per wheel notch"})
            .field(&UiScrollComponent::drag_to_scroll, "drag_to_scroll", {.tooltip = "Dragging the content (touch or mouse) scrolls it"})
            .commit();
        scene::Schema<UiSliderComponent>("UiSlider", "UI")
            .field(&UiSliderComponent::value, "value", {.speed = 0.01f})
            .field(&UiSliderComponent::min_value, "min_value", {.speed = 0.01f})
            .field(&UiSliderComponent::max_value, "max_value", {.speed = 0.01f})
            .field(&UiSliderComponent::step, "step", {.min = 0, .speed = 0.01f, .tooltip = "Snap increment; 0 = continuous"})
            .field(&UiSliderComponent::vertical, "vertical", {.tooltip = "Bottom is the minimum"})
            .field(&UiSliderComponent::interactable, "interactable")
            .field(&UiSliderComponent::action, "action", {.tooltip = "Passed to on_value_changed(slider, action, value)"})
            .field(&UiSliderComponent::track, "track")
            .field(&UiSliderComponent::fill, "fill")
            .field(&UiSliderComponent::handle, "handle")
            .field(&UiSliderComponent::track_thickness, "track_thickness", {.min = 0, .max = 200, .speed = 0.25f})
            .field(&UiSliderComponent::handle_size, "handle_size", {.min = 0, .max = 400, .speed = 0.25f})
            .commit();
        scene::Schema<UiToggleComponent>("UiToggle", "UI")
            .field(&UiToggleComponent::on, "on")
            .field(&UiToggleComponent::interactable, "interactable")
            .field(&UiToggleComponent::action, "action", {.tooltip = "Passed to on_value_changed(toggle, action, on)"})
            .field(&UiToggleComponent::off_color, "off_color")
            .field(&UiToggleComponent::on_color, "on_color")
            .field(&UiToggleComponent::knob, "knob")
            .commit();
        scene::Schema<UiTextInputComponent>("UiTextInput", "UI")
            .field(&UiTextInputComponent::text, "text")
            .field(&UiTextInputComponent::placeholder, "placeholder")
            .field(&UiTextInputComponent::max_length, "max_length", {.min = 1, .max = 100000, .tooltip = "Characters"})
            .field(&UiTextInputComponent::password, "password", {.tooltip = "Show * per character"})
            .field(&UiTextInputComponent::interactable, "interactable")
            .field(&UiTextInputComponent::action, "action", {.tooltip = "Passed to on_value_changed and on_submit"})
            .field(&UiTextInputComponent::font_size, "font_size", {.min = 1, .max = 1000, .speed = 0.5f})
            .field(&UiTextInputComponent::font, "font", {.tooltip = "Font asset path under assets/; empty = built-in"})
            .field(&UiTextInputComponent::color, "color")
            .field(&UiTextInputComponent::placeholder_color, "placeholder_color")
            .field(&UiTextInputComponent::background, "background")
            .field(&UiTextInputComponent::border, "border")
            .field(&UiTextInputComponent::focused_border, "focused_border")
            .field(&UiTextInputComponent::selection_color, "selection_color")
            .field(&UiTextInputComponent::corner_radius, "corner_radius", {.min = 0, .max = 1000, .speed = 0.5f})
            .field(&UiTextInputComponent::padding, "padding", {.min = 0, .max = 1000, .speed = 0.5f})
            .enumeration(&UiTextInputComponent::direction, "direction", {"auto", "ltr", "rtl"})
            .commit();
        scene::Schema<UiProgressBarComponent>("UiProgressBar", "UI")
            .field(&UiProgressBarComponent::value, "value", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&UiProgressBarComponent::vertical, "vertical", {.tooltip = "Fill bottom to top"})
            .field(&UiProgressBarComponent::background, "background")
            .field(&UiProgressBarComponent::fill, "fill")
            .field(&UiProgressBarComponent::corner_radius, "corner_radius", {.min = 0, .max = 1000, .speed = 0.5f})
            .commit();
        scene::Schema<UiLayoutComponent>("UiLayout", "UI")
            .enumeration(&UiLayoutComponent::direction, "direction", {"vertical", "horizontal"})
            .field(&UiLayoutComponent::spacing, "spacing", {.min = 0, .max = 1000, .speed = 0.5f})
            .field(&UiLayoutComponent::padding, "padding", {.min = 0, .max = 1000, .speed = 0.5f})
            .enumeration(&UiLayoutComponent::align, "align", {"start", "center", "end", "stretch"})
            .commit();
    });
}

void set_screen_size(Scene& scene, math::Vec2 size) {
    frame_of(scene).screen = {std::max(size.x, 1.0f), std::max(size.y, 1.0f)};
}
math::Vec2 screen_size(Scene& scene) { return frame_of(scene).screen; }

void set_safe_insets(Scene& scene, SafeInsets insets) {
    const auto clean = [](float v) { return std::isfinite(v) ? std::max(v, 0.0f) : 0.0f; };
    frame_of(scene).insets = {clean(insets.left), clean(insets.top), clean(insets.right), clean(insets.bottom)};
}
SafeInsets safe_insets(Scene& scene) { return frame_of(scene).insets; }

namespace {
// One axis of the safe area: [lo, size - hi], or the point where they meet when they overlap.
void safe_span(float size, float lo, float hi, float& start, float& extent) {
    if (lo + hi <= size) {
        start = lo;
        extent = size - lo - hi;
        return;
    }
    start = lo + hi > 0 ? size * lo / (lo + hi) : 0.0f;
    extent = 0;
}
Rect safe_rect(const UiFrame& f) {
    Rect r;
    safe_span(f.screen.x, f.insets.left, f.insets.right, r.x, r.w);
    safe_span(f.screen.y, f.insets.top, f.insets.bottom, r.y, r.h);
    return r;
}
} // namespace

Rect safe_area(Scene& scene) { return safe_rect(frame_of(scene)); }

void layout(Scene& scene) {
    GAMUT_PROFILE_SCOPE("ui.layout");
    ecs::World& w = scene.world();
    UiFrame& f = frame_of(scene);
    f.order.clear();
    const std::uint64_t clicks = f.stats.clicks;
    f.stats = {};
    f.stats.clicks = static_cast<std::uint32_t>(clicks);
    f.modal_order = 0;

    // Detached or removed elements lose their state; everything else is recomputed below.
    std::vector<Entity> stale;
    w.each<UiStateComponent>([&](Entity e, UiStateComponent& st) {
        st.visible = false;
        if (!w.has<UiRectComponent>(e) && !w.has<UiCanvasComponent>(e)) stale.push_back(e);
    });
    for (const Entity e : stale) w.remove<UiStateComponent>(e);
    // Add missing state before walking, so component pointers stay valid during the walk.
    std::vector<Entity> missing;
    w.each_excluding<UiRectComponent>(ecs::World::Exclude<UiStateComponent>{}, [&](Entity e, UiRectComponent&) { missing.push_back(e); });
    w.each_excluding<UiCanvasComponent>(ecs::World::Exclude<UiStateComponent>{}, [&](Entity e, UiCanvasComponent&) { missing.push_back(e); });
    for (const Entity e : missing)
        if (!w.has<UiStateComponent>(e)) w.add<UiStateComponent>(e);

    struct Root {
        Entity e;
        std::int32_t sort;
        std::uint32_t index;
    };
    std::vector<Root> roots;
    w.each<UiCanvasComponent>([&](Entity e, UiCanvasComponent& c) {
        roots.push_back({e, c.sort_order, static_cast<std::uint32_t>(roots.size())});
    });
    std::stable_sort(roots.begin(), roots.end(), [](const Root& a, const Root& b) { return a.sort < b.sort; });
    Walker walker{scene, f, {}, 1, 1};
    walker.text_scale = accessibility(scene).text_scale;
    const Rect screen{0, 0, f.screen.x, f.screen.y};
    const Rect safe = safe_rect(f);
    for (const Root& r : roots) {
        const auto& c = *w.get<UiCanvasComponent>(r.e);
        auto& st = *w.get<UiStateComponent>(r.e);
        walker.canvas = r.e;
        walker.scale = canvas_scale(c, f.screen);
        st.rect = screen;
        st.clip = screen;
        st.scale = walker.scale;
        st.opacity = 1;
        st.canvas = r.e;
        st.visible = c.visible;
        ++f.stats.canvases;
        if (c.visible) {
            st.order = walker.next_order++;
            f.order.push_back(r.e);
            if (c.blocks_input) f.modal_order = st.order; // only this canvas and those above take the pointer
        } else {
            st.order = 0;
        }
        // A safe-area canvas keeps its own rect (the screen) but lays children out in the safe area.
        walker.children(r.e, c.use_safe_area ? safe : screen, screen, c.visible, 1.0f);
    }
}

void update(Scene& scene, const gameplay::InputSource* input) {
    GAMUT_PROFILE_SCOPE("ui.update");
    layout(scene);
    ecs::World& w = scene.world();
    UiFrame& f = frame_of(scene);
    ++f.tick;
    if (f.tick % 600 == 0) // forget caret stops of destroyed fields
        std::erase_if(f.stops, [&](const auto& kv) {
            return !w.alive(Entity{static_cast<std::uint32_t>(kv.first), static_cast<std::uint32_t>(kv.first >> 32)});
        });
    // Events from the previous update (or delivered to scripts) are dropped; clicks made later
    // through click() (scripts, tools) survive into this frame's list.
    const std::size_t cut = std::min(f.events.size(), std::max(f.carry_from, f.delivered));
    f.events.erase(f.events.begin(), f.events.begin() + static_cast<std::ptrdiff_t>(cut));
    f.delivered = 0;
    w.each<UiStateComponent>([](Entity, UiStateComponent& st) {
        st.hovered = false;
        st.pressed = false;
        st.focused = false;
    });
    if (!f.focus.is_null() && !is_interactable(scene, f.focus)) f.focus = {};
    if (!f.focus_link.text.is_null() && !link_drawn(f, f.focus_link)) f.focus_link = {};
    const LinkRef previous_hover_link = std::exchange(f.hover_link, LinkRef{});
    if (!f.capture.is_null() && !is_interactable(scene, f.capture)) f.capture = {};
    if (!f.editing.is_null() && (!is_interactable(scene, f.editing) || !w.has<UiTextInputComponent>(f.editing))) f.editing = {};
    ++f.blink;

    Entity hovered;
    const Entity focus_before = f.focus;
    const LinkRef link_focus_before = f.focus_link;

    bool scrolled = false;
    f.pointer_over = f.modal_order > 0;
    if (input) {
        const math::Vec2 p = input->mouse_position();
        hovered = pick_where(scene, f, p, [&](Entity e) { return is_interactable(scene, e); });
        if (!f.pointer_over) f.pointer_over = !pick_where(scene, f, p, [&](Entity e) { return blocks_pointer(scene, e); }).is_null();
        if (!hovered.is_null() && hovered != f.hovered) {
            const auto* st = w.get<UiStateComponent>(hovered);
            const auto* c = st ? w.get<UiCanvasComponent>(st->canvas) : nullptr;
            if (c && c->keyboard_navigation) {
                f.focus = hovered;
                f.focus_link = {};
            }
        }
        // A link (ADR-1458) under the pointer, unless a widget drawn above its text is there.
        const LinkSpan* link = link_at(scene, p);
        if (link) {
            const std::uint32_t text_order = w.get<UiStateComponent>(link->text)->order;
            for (auto it = f.order.rbegin(); it != f.order.rend() && link; ++it) {
                const auto* st = w.get<UiStateComponent>(*it);
                if (!st || st->order <= text_order) break; // f.order is in draw order
                if (st->visible && st->rect.contains(p) && st->clip.contains(p) && blocks_pointer(scene, *it)) link = nullptr;
            }
        }
        if (link) {
            f.pointer_over = true;
            f.hover_link = {link->text, link->id};
            const auto* st = w.get<UiStateComponent>(link->text);
            const auto* c = st ? w.get<UiCanvasComponent>(st->canvas) : nullptr;
            if (c && c->keyboard_navigation && f.hover_link != previous_hover_link) {
                f.focus = {};
                f.focus_link = f.hover_link;
            }
        }
        if (input->mouse_pressed(0)) {
            if (!f.editing.is_null() && hovered != f.editing) f.editing = {}; // click elsewhere ends editing
            f.link_press_text = {};
            if (link) { // the link takes the press, not a button the text sits on
                f.link_press_text = link->text;
                f.link_press_id = link->id;
            } else {
                if (!hovered.is_null()) f.capture = hovered;
                if (is_text_field(scene, hovered)) press_text_field(scene, f, *input, hovered, p);
            }
        }
        if (!f.link_press_text.is_null() && !input->mouse_down(0)) {
            if (link && link->text == f.link_press_text && link->id == f.link_press_id)
                emit(scene, f.link_press_text, f.link_press_id, UiEventKind::Link);
            f.link_press_text = {};
        }
        scrolled = scroll_input(scene, f, *input, p);
        if (f.selecting) {
            f.drag_view = {}; // a drag inside a text field selects text, it does not scroll the view
            f.dragging = false;
            if (!input->mouse_down(0) || f.editing.is_null()) f.selecting = false;
            else drag_text_selection(scene, f, p);
        }
        if (!f.capture.is_null()) {
            const bool slider = w.has<UiSliderComponent>(f.capture);
            if (slider && input->mouse_down(0)) { // dragging: the value follows the pointer anywhere
                (void)set_slider(scene, f.capture, slider_at(*w.get<UiSliderComponent>(f.capture), *w.get<UiStateComponent>(f.capture), p));
                w.get<UiStateComponent>(f.capture)->pressed = true;
            } else if (!input->mouse_down(0)) {
                if (f.capture == hovered && !slider) (void)click(scene, f.capture);
                f.capture = {};
            } else if (f.capture == hovered) {
                w.get<UiStateComponent>(hovered)->pressed = true;
            }
        }

        // Text editing takes the keyboard; otherwise focused sliders step with Left/Right.
        const bool typing = !f.editing.is_null();
        if (typing) edit_text(scene, f, *input);
        if (f.editing.is_null()) {
            f.composition.clear();
            f.input_area.reset();
        }
        if (!typing && !f.focus.is_null()) {
            if (const auto* sl = w.get<UiSliderComponent>(f.focus)) {
                const float step = sl->step > 0 ? sl->step : (sl->max_value - sl->min_value) / 20.0f;
                const int dir = (input->key_pressed("Right") || input->key_pressed("D") ? 1 : 0) -
                                (input->key_pressed("Left") || input->key_pressed("A") ? 1 : 0);
                if (dir != 0) (void)set_slider(scene, f.focus, sl->value + static_cast<float>(dir) * step);
            }
        }

        // Keyboard navigation on the topmost navigable canvas the pointer may reach.
        Entity nav_canvas;
        std::uint32_t nav_order = 0;
        w.each<UiCanvasComponent, UiStateComponent>([&](Entity e, UiCanvasComponent& c, UiStateComponent& st) {
            if (c.visible && c.keyboard_navigation && st.order >= f.modal_order && st.order > nav_order) {
                nav_canvas = e;
                nav_order = st.order;
            }
        });
        if (!nav_canvas.is_null() && !typing) {
            // Stops: widgets, and the drawn links of each text in reading order (ADR-1461).
            std::vector<LinkRef> stops;
            for (const Entity e : f.order) {
                const auto* st = w.get<UiStateComponent>(e);
                if (!st || st->canvas != nav_canvas) continue;
                if (is_interactable(scene, e)) stops.push_back({e, {}});
                for (const LinkSpan& l : f.links)
                    if (l.text == e && std::none_of(stops.begin(), stops.end(), [&](const LinkRef& r) { return r.text == e && r.id == l.id; }))
                        stops.push_back({e, l.id});
            }
            if (!stops.empty()) {
                const LinkRef current = f.focus.is_null() ? f.focus_link : LinkRef{f.focus, {}};
                const auto it = current.text.is_null() ? stops.end() : std::find(stops.begin(), stops.end(), current);
                const bool up = input->key_pressed("Up") || input->key_pressed("W");
                const bool down = input->key_pressed("Down") || input->key_pressed("S");
                std::optional<LinkRef> next;
                if (it == stops.end()) {
                    if (up) next = stops.back();
                    else if (down) next = stops.front();
                } else if (up) {
                    next = it == stops.begin() ? stops.back() : *(it - 1);
                } else if (down) {
                    next = it + 1 == stops.end() ? stops.front() : *(it + 1);
                }
                if (next) {
                    f.focus = next->id.empty() ? next->text : Entity{};
                    f.focus_link = next->id.empty() ? LinkRef{} : *next;
                }
                if (input->key_pressed("Enter") || input->key_pressed("Space")) {
                    if (!f.focus.is_null()) (void)click(scene, f.focus);
                    else if (!f.focus_link.text.is_null()) emit(scene, f.focus_link.text, f.focus_link.id, UiEventKind::Link);
                }
            }
        }
    }
    if (f.focus != focus_before && !f.focus.is_null()) scrolled = scroll_into_view(scene, f.focus) || scrolled;
    if (f.focus_link != link_focus_before && !f.focus_link.text.is_null())
        scrolled = scroll_into_view(scene, f.focus_link.text) || scrolled;
    if (scrolled) {
        layout(scene); // draw this frame's positions; hover follows the moved content next update
        if (!hovered.is_null() && !is_interactable(scene, hovered)) hovered = {};
    }
    f.hovered = hovered;
    if (!hovered.is_null()) w.get<UiStateComponent>(hovered)->hovered = true;
    if (!f.focus.is_null()) w.get<UiStateComponent>(f.focus)->focused = true;
    f.carry_from = f.events.size();
}

void add_ui_systems(gameplay::Simulation& sim) {
    register_components();
    const gameplay::Simulation* s = &sim;
    sim.add_system("ui.update", gameplay::Phase::PreUpdate, [s](Scene& scene, const gameplay::FrameTime&) { update(scene, s->input); });
    sim.add_system("ui.accessibility", gameplay::Phase::PostUpdate,
                   [](Scene& scene, const gameplay::FrameTime& t) { update_accessibility(scene, t.dt); });
}

const std::vector<ClickEvent>& events(Scene& scene) { return frame_of(scene).events; }
void mark_events_delivered(Scene& scene) {
    UiFrame& f = frame_of(scene);
    f.delivered = f.events.size();
}
const UiStats& stats(Scene& scene) { return frame_of(scene).stats; }
bool pointer_over_ui(Scene& scene) { return frame_of(scene).pointer_over; }

bool scroll_to(Scene& scene, Entity view, math::Vec2 offset) {
    auto* sc = scene.world().get<UiScrollComponent>(view);
    if (!sc) return false;
    sc->offset = {std::max(0.0f, offset.x), std::max(0.0f, offset.y)};
    layout(scene); // clamps to the range and moves the content
    return true;
}

Entity pick(Scene& scene, math::Vec2 point, bool buttons_only) {
    const UiFrame& f = frame_of(scene);
    return pick_where(scene, f, point, [&](Entity e) {
        return buttons_only ? is_interactable(scene, e) : scene.world().has<UiRectComponent>(e);
    });
}

Entity focused(Scene& scene) { return frame_of(scene).focus; }

void focus(Scene& scene, Entity button) {
    UiFrame& f = frame_of(scene);
    f.focus = button.is_null() || is_interactable(scene, button) ? button : Entity{};
    f.focus_link = {};
}

LinkRef focused_link(Scene& scene) { return frame_of(scene).focus_link; }
LinkRef hovered_link(Scene& scene) { return frame_of(scene).hover_link; }

bool focus_link(Scene& scene, Entity text, std::string_view id) {
    UiFrame& f = frame_of(scene);
    if (text.is_null()) {
        f.focus_link = {};
        return true;
    }
    const LinkRef r{text, std::string(id)};
    if (!link_drawn(f, r)) return false;
    f.focus = {};
    f.focus_link = r;
    return true;
}

bool click(Scene& scene, Entity button) {
    if (!scene.world().alive(button) || !is_interactable(scene, button)) return false;
    ecs::World& w = scene.world();
    UiFrame& f = frame_of(scene);
    if (auto* t = w.get<UiToggleComponent>(button); t && !w.has<UiButtonComponent>(button)) {
        t->on = !t->on;
        emit(scene, button, t->action, UiEventKind::Changed, t->on ? 1.0f : 0.0f);
    } else if (w.has<UiTextInputComponent>(button) && !w.has<UiButtonComponent>(button)) {
        return begin_editing(scene, button);
    } else if (const auto* b = w.get<UiButtonComponent>(button)) {
        f.events.push_back({button, b->action});
    } else {
        return false; // sliders have no click
    }
    ++w.get<UiStateComponent>(button)->clicks;
    ++f.stats.clicks;
    return true;
}

bool set_value(Scene& scene, Entity widget, float value) {
    ecs::World& w = scene.world();
    if (!w.alive(widget)) return false;
    if (w.has<UiSliderComponent>(widget)) return set_slider(scene, widget, value);
    if (auto* t = w.get<UiToggleComponent>(widget)) {
        const bool on = value != 0.0f;
        if (t->on == on) return false;
        t->on = on;
        emit(scene, widget, t->action, UiEventKind::Changed, on ? 1.0f : 0.0f);
        return true;
    }
    return false;
}

void set_link_spans(Scene& scene, std::vector<LinkSpan> spans) { frame_of(scene).links = std::move(spans); }

void set_text_input_area(Scene& scene, std::optional<TextInputArea> area) {
    UiFrame& f = frame_of(scene);
    f.input_area = f.editing.is_null() ? std::nullopt : area;
}
std::optional<TextInputArea> text_input_area(Scene& scene) { return frame_of(scene).input_area; }

const LinkSpan* link_at(Scene& scene, math::Vec2 p) {
    const UiFrame& f = frame_of(scene);
    const LinkSpan* best = nullptr;
    std::uint32_t best_order = 0;
    for (const LinkSpan& l : f.links) {
        if (p.x < l.rect.x || p.y < l.rect.y || p.x >= l.rect.x + l.rect.w || p.y >= l.rect.y + l.rect.h) continue;
        const auto* st = scene.world().alive(l.text) ? scene.world().get<UiStateComponent>(l.text) : nullptr;
        if (!st || !st->visible || st->opacity <= 0.0f || st->order <= f.modal_order) continue;
        if (!best || st->order >= best_order) {
            best = &l;
            best_order = st->order;
        }
    }
    return best;
}

Entity editing(Scene& scene) { return frame_of(scene).editing; }

bool begin_editing(Scene& scene, Entity field) {
    const auto* ti = scene.world().alive(field) ? scene.world().get<UiTextInputComponent>(field) : nullptr;
    if (!ti || !is_interactable(scene, field)) return false;
    UiFrame& f = frame_of(scene);
    if (f.editing == field) return true; // already editing: keep the caret and selection
    f.editing = field;
    f.focus = field;
    f.caret = f.anchor = ti->text.size();
    f.held = {};
    f.blink = 0;
    return true;
}

void end_editing(Scene& scene) { frame_of(scene).editing = {}; }

TextSelection text_selection(Scene& scene) {
    const UiFrame& f = frame_of(scene);
    return {f.anchor, f.caret};
}

void set_text_selection(Scene& scene, std::size_t anchor, std::size_t caret) {
    UiFrame& f = frame_of(scene);
    const auto* ti = f.editing.is_null() ? nullptr : scene.world().get<UiTextInputComponent>(f.editing);
    if (!ti) return;
    f.anchor = snap_cp(ti->text, anchor);
    f.caret = snap_cp(ti->text, caret);
    f.blink = 0;
}

void set_caret_stops(Scene& scene, Entity field, std::vector<CaretStop> stops) {
    frame_of(scene).stops[field.bits()] = std::move(stops);
}

std::size_t caret_at_point(Scene& scene, Entity field, math::Vec2 p) {
    const auto* ti = scene.world().alive(field) ? scene.world().get<UiTextInputComponent>(field) : nullptr;
    return ti ? caret_from_stops(frame_of(scene), *ti, field, p) : 0;
}

namespace {
// The id of a <link=...> tag: bare (`<link=shop>`) or quoted (`<link="a b">`, `<link='x'>`). Empty
// or unterminated ids are not links, so the tag stays literal.
bool link_id(std::string_view v, std::string_view& out) {
    if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front()) v = v.substr(1, v.size() - 2);
    else if (v.find_first_of("\"' ") != std::string_view::npos) return false;
    if (v.empty()) return false;
    out = v;
    return true;
}
} // namespace

namespace {
// The value of a <size=...> tag as a scale of `base`: pixels ("24"), a percentage ("150%") or
// pixels added to the enclosing size ("+4", "-2"). Results outside 0.25x to 4x are clamped.
bool size_scale(std::string_view v, float base, float enclosing, float& out) {
    if (v.empty() || v.size() > 12 || !(base > 0)) return false;
    bool percent = false, relative = false;
    if (v.back() == '%') {
        percent = true;
        v.remove_suffix(1);
    }
    if (!percent && (v.front() == '+' || v.front() == '-')) relative = true;
    if (v.size() > 1 && v.front() == '+') v.remove_prefix(1); // from_chars takes no plus sign
    float n = 0;
    const auto [end, ec] = gamut::from_chars_float_fixed(v.data(), v.data() + v.size(), n);
    if (ec != std::errc{} || end != v.data() + v.size() || !std::isfinite(n)) return false;
    const float scale = percent ? n / 100.0f : relative ? enclosing + n / base : n / base;
    if (!(scale > 0)) return false;
    out = std::clamp(scale, 0.25f, 4.0f);
    return true;
}
} // namespace

std::vector<TextRun> parse_rich_text(std::string_view text, math::Color base, bool bold, float opacity, float base_size) {
    std::vector<TextRun> runs;
    std::vector<float> sizes{1.0f}; // <size> scales, innermost last
    std::vector<std::string> fonts; // <font> asset paths, innermost last
    std::vector<math::Color> colors{base};
    std::vector<std::string> links; // <link> ids, innermost last (ADR-1458)
    const int bold_floor = bold ? 1 : 0;
    int bold_depth = bold_floor, italic_depth = 0, underline_depth = 0, strike_depth = 0;
    std::string cur;
    const auto same = [](const math::Color& a, const math::Color& b) { return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a; };
    auto flush = [&] {
        if (cur.empty()) return;
        const TextRun style{{}, colors.back(), bold_depth > 0, italic_depth > 0, underline_depth > 0, strike_depth > 0,
                            links.empty() ? std::string{} : links.back(), sizes.back(),
                            fonts.empty() ? std::string{} : fonts.back()};
        if (!runs.empty() && runs.back().bold == style.bold && runs.back().italic == style.italic &&
            runs.back().underline == style.underline && runs.back().strike == style.strike && same(runs.back().color, style.color) &&
            runs.back().link == style.link && runs.back().scale == style.scale && runs.back().font == style.font)
            runs.back().text += cur;
        else {
            runs.push_back(style);
            runs.back().text = cur;
        }
        cur.clear();
    };
    const auto open_close = [&](std::string_view tag, std::string_view name, int& depth, int floor) {
        if (tag == name) {
            flush();
            ++depth;
            return true;
        }
        if (tag.size() == name.size() + 1 && tag[0] == '/' && tag.substr(1) == name) {
            flush();
            depth = std::max(floor, depth - 1);
            return true;
        }
        return false;
    };
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] == '<') {
            const std::size_t j = text.find('>', i);
            if (j != std::string_view::npos) {
                const std::string_view tag = text.substr(i + 1, j - i - 1);
                math::Color c;
                bool handled = true;
                if (open_close(tag, "b", bold_depth, bold_floor) || open_close(tag, "i", italic_depth, 0) ||
                    open_close(tag, "u", underline_depth, 0) || open_close(tag, "s", strike_depth, 0)) {
                } else if (tag == "/color") {
                    flush();
                    if (colors.size() > 1) colors.pop_back();
                } else if (tag.size() > 6 && tag.substr(0, 6) == "color=" && parse_color_name(tag.substr(6), c)) {
                    flush();
                    c.a *= opacity;
                    colors.push_back(c);
                } else if (float sc = 1; tag.size() > 5 && tag.substr(0, 5) == "size=" && size_scale(tag.substr(5), base_size, sizes.back(), sc)) {
                    flush();
                    if (sizes.size() < 64) sizes.push_back(sc);
                } else if (std::string_view path; tag.size() > 5 && tag.substr(0, 5) == "font=" && link_id(tag.substr(5), path) &&
                                                  path.size() <= 260) {
                    flush();
                    if (fonts.size() < 64) fonts.emplace_back(path);
                } else if (tag == "/font") {
                    flush();
                    if (!fonts.empty()) fonts.pop_back();
                } else if (tag == "/size") {
                    flush();
                    if (sizes.size() > 1) sizes.pop_back();
                } else if (tag == "/link") {
                    flush();
                    if (!links.empty()) links.pop_back();
                } else if (std::string_view id; tag.size() > 5 && tag.substr(0, 5) == "link=" && link_id(tag.substr(5), id)) {
                    flush();
                    links.emplace_back(id);
                } else handled = false;
                if (handled) {
                    i = j + 1;
                    continue;
                }
            }
        }
        cur += text[i++];
    }
    flush();
    return runs;
}

namespace {
// The element's component, or a copy restyled by its style sheet (ADR-2513).
template <typename T>
const T* styled(ecs::World& w, Entity e, const ResolvedStyle* rs, std::optional<T>& slot) {
    const T* c = w.get<T>(e);
    if (!c || !rs) return c;
    slot.emplace(*c);
    apply_style(*slot, *rs);
    return &*slot;
}
} // namespace

void build_draw_list(Scene& scene, std::vector<DrawItem>& out) {
    out.clear();
    ecs::World& w = scene.world();
    const UiFrame& f = frame_of(scene);
    const Localization* loc = localization_of(scene);
    // Style sheets (ADR-2513): each canvas's sheet is looked up once per draw list, and elements
    // draw from styled copies of their components.
    std::vector<std::pair<Entity, std::shared_ptr<const StyleSheet>>> sheets;
    const auto sheet_for = [&](Entity canvas) -> const StyleSheet* {
        for (const auto& [c, sh] : sheets)
            if (c == canvas) return sh.get();
        sheets.emplace_back(canvas, canvas_style_sheet(scene, canvas));
        return sheets.back().second.get();
    };
    for (const Entity e : f.order) {
        const auto* st = w.get<UiStateComponent>(e);
        if (!st || !st->visible || st->opacity <= 0.0f || w.has<UiCanvasComponent>(e)) continue;
        if (st->clip.w <= 0 || st->clip.h <= 0) continue;
        ResolvedStyle resolved;
        if (const StyleSheet* sheet = sheet_for(st->canvas)) resolved = resolve_style(scene, *sheet, e);
        const ResolvedStyle* rs = resolved.empty() ? nullptr : &resolved;
        std::optional<UiPanelComponent> panel_s;
        std::optional<UiButtonComponent> button_s;
        std::optional<UiProgressBarComponent> pb_s;
        std::optional<UiSliderComponent> sl_s;
        std::optional<UiToggleComponent> tg_s;
        std::optional<UiTextInputComponent> ti_s;
        std::optional<UiImageComponent> img_s;
        std::optional<UiTextComponent> txt_s;
        const auto* panel = styled(w, e, rs, panel_s);
        const auto* button = styled(w, e, rs, button_s);
        if (panel || button) {
            DrawItem d;
            d.kind = DrawItem::Kind::Rect;
            d.entity = e;
            d.rect = st->rect;
            d.clip = st->clip;
            d.corner_radius = (panel ? panel->corner_radius : 10.0f) * st->scale;
            if (panel) {
                d.border_color = with_opacity(panel->border_color, st->opacity);
                d.border_width = panel->border_width * st->scale;
            }
            math::Color c = panel ? panel->color : math::Color{};
            if (button) {
                if (!button->interactable) c = button->disabled;
                else if (st->pressed) c = button->pressed;
                else if (st->hovered || st->focused) c = button->hovered;
                else c = button->normal;
            }
            d.color = with_opacity(c, st->opacity);
            if (d.color.a > 0 || (d.border_width > 0 && d.border_color.a > 0)) out.push_back(std::move(d));
        }
        auto rect_item = [&](Rect r, math::Color c, float radius, math::Color border = {}, float border_width = 0) {
            DrawItem d;
            d.kind = DrawItem::Kind::Rect;
            d.entity = e;
            d.rect = r;
            d.clip = st->clip;
            d.color = with_opacity(c, st->opacity);
            d.corner_radius = radius;
            d.border_color = with_opacity(border, st->opacity);
            d.border_width = border_width;
            if (d.color.a > 0 || (d.border_width > 0 && d.border_color.a > 0)) out.push_back(std::move(d));
        };
        const Rect& R = st->rect;
        const bool emphasised = st->hovered || st->focused || st->pressed;
        if (const auto* pb = styled(w, e, rs, pb_s)) {
            const float v = std::clamp(pb->value, 0.0f, 1.0f), r = pb->corner_radius * st->scale;
            rect_item(R, pb->background, r);
            if (v > 0) rect_item(pb->vertical ? Rect{R.x, R.y + R.h * (1 - v), R.w, R.h * v} : Rect{R.x, R.y, R.w * v, R.h}, pb->fill, r);
        }
        if (const auto* sl = styled(w, e, rs, sl_s)) {
            const float range = sl->max_value - sl->min_value;
            const float t = range != 0 ? std::clamp((sl->value - sl->min_value) / range, 0.0f, 1.0f) : 0.0f;
            const float hs = sl->handle_size * st->scale, th = sl->track_thickness * st->scale;
            const float alpha = sl->interactable ? 1.0f : 0.45f;
            auto dim = [&](math::Color c) { return math::Color{c.r, c.g, c.b, c.a * alpha}; };
            if (sl->vertical) {
                const float cx = R.x + R.w * 0.5f, hy = R.y + hs * 0.5f + (1 - t) * std::max(R.h - hs, 0.0f);
                rect_item({cx - th * 0.5f, R.y + hs * 0.5f, th, std::max(R.h - hs, 0.0f)}, dim(sl->track), th * 0.5f);
                rect_item({cx - th * 0.5f, hy, th, R.y + R.h - hs * 0.5f - hy}, dim(sl->fill), th * 0.5f);
                rect_item({cx - hs * 0.5f, hy - hs * 0.5f, hs, hs}, dim(sl->handle), hs * 0.5f, sl->fill, emphasised ? 2 * st->scale : 0);
            } else {
                const float cy = R.y + R.h * 0.5f, hx = R.x + hs * 0.5f + t * std::max(R.w - hs, 0.0f);
                rect_item({R.x + hs * 0.5f, cy - th * 0.5f, std::max(R.w - hs, 0.0f), th}, dim(sl->track), th * 0.5f);
                rect_item({R.x + hs * 0.5f, cy - th * 0.5f, hx - (R.x + hs * 0.5f), th}, dim(sl->fill), th * 0.5f);
                rect_item({hx - hs * 0.5f, cy - hs * 0.5f, hs, hs}, dim(sl->handle), hs * 0.5f, sl->fill, emphasised ? 2 * st->scale : 0);
            }
        }
        if (const auto* tg = styled(w, e, rs, tg_s)) {
            const float alpha = tg->interactable ? 1.0f : 0.45f;
            math::Color track = tg->on ? tg->on_color : tg->off_color;
            track.a *= alpha;
            rect_item(R, track, R.h * 0.5f, math::Color{1, 1, 1, 0.6f}, emphasised ? 2 * st->scale : 0);
            const float inset = std::max(2.0f, R.h * 0.1f), k = R.h - 2 * inset;
            math::Color knob = tg->knob;
            knob.a *= alpha;
            rect_item({tg->on ? R.x + R.w - inset - k : R.x + inset, R.y + inset, k, k}, knob, k * 0.5f);
        }
        if (const auto* ti = styled(w, e, rs, ti_s)) {
            const bool is_editing = f.editing == e;
            rect_item(R, ti->background, ti->corner_radius * st->scale, is_editing || st->focused ? ti->focused_border : ti->border,
                      (is_editing ? 2.0f : 1.0f) * st->scale);
            const float pad = ti->padding * st->scale;
            DrawItem d;
            d.kind = DrawItem::Kind::Text;
            d.entity = e;
            d.rect = {R.x + pad, R.y, std::max(0.0f, R.w - 2 * pad), R.h};
            d.clip = st->clip.intersect(d.rect);
            d.font = ti->font;
            d.font_size = std::max(1.0f, ti->font_size * st->scale);
            d.align = TextAlign::Left;
            d.vertical_align = VerticalAlign::Middle;
            d.shadow_color = {0, 0, 0, 0};
            d.opacity = st->opacity;
            d.scroll_to_caret = true;
            d.direction = ti->direction;
            const std::size_t caret = std::min(f.caret, ti->text.size());
            if (ti->text.empty()) {
                d.text = is_editing ? std::string{} : ti->placeholder;
                d.color = with_opacity(ti->placeholder_color, st->opacity);
                if (is_editing) d.color = with_opacity(ti->color, st->opacity);
            } else if (ti->password) {
                d.text.assign(codepoints(ti->text), '*');
                d.color = with_opacity(ti->color, st->opacity);
            } else {
                d.text = ti->text;
                d.color = with_opacity(ti->color, st->opacity);
            }
            if (is_editing) {
                // Offsets into the drawn text: password fields draw one '*' per code point.
                const auto drawn = [&](std::size_t off) {
                    return static_cast<int>(ti->password ? codepoints(std::string_view(ti->text).substr(0, off)) : off);
                };
                const std::size_t anchor = std::min(f.anchor, ti->text.size());
                d.caret = drawn(caret);
                d.caret_visible = (f.blink / 30) % 2 == 0;
                if (!f.composition.empty() && !ti->password) {
                    // The IME's reading sits at the caret, underlined, with the caret at its cursor;
                    // the selection it will replace is not highlighted meanwhile.
                    d.text.insert(caret, f.composition);
                    d.composition_begin = static_cast<int>(caret);
                    d.composition_end = static_cast<int>(caret + f.composition.size());
                    d.caret = static_cast<int>(caret + f.composition_cursor);
                    d.color = with_opacity(ti->color, st->opacity);
                } else if (anchor != caret) {
                    d.selection_begin = drawn(std::min(anchor, caret));
                    d.selection_end = drawn(std::max(anchor, caret));
                    d.selection_color = with_opacity(ti->selection_color, st->opacity);
                }
            }
            if ((!d.text.empty() || d.caret >= 0) && d.color.a > 0) out.push_back(std::move(d));
        }
        if (const auto* img = styled(w, e, rs, img_s)) {
            DrawItem d;
            d.kind = DrawItem::Kind::Image;
            d.entity = e;
            d.rect = st->rect;
            d.clip = st->clip;
            d.color = with_opacity(img->tint, st->opacity);
            d.texture = img->texture;
            d.preserve_aspect = img->preserve_aspect;
            d.corner_radius = img->corner_radius * st->scale;
            if (d.color.a > 0) out.push_back(std::move(d));
        }
        const UiTextComponent* txt = styled(w, e, rs, txt_s);
        const std::string shown = txt ? shown_text(*txt, loc) : std::string();
        if (txt && !shown.empty()) {
            DrawItem d;
            d.kind = DrawItem::Kind::Text;
            d.entity = e;
            d.rect = st->rect;
            d.clip = st->clip;
            d.color = with_opacity(txt->color, st->opacity);
            d.text = shown;
            d.font = txt->font;
            d.font_size = std::max(1.0f, txt->font_size * st->scale);
            d.markup_size = txt->font_size;
            d.align = txt->align;
            d.vertical_align = txt->vertical_align;
            d.wrap = txt->wrap;
            d.bold = txt->bold;
            d.shadow_color = with_opacity(txt->shadow_color, st->opacity);
            d.shadow_offset = {txt->shadow_offset.x * st->scale, txt->shadow_offset.y * st->scale};
            d.rich = txt->rich;
            d.direction = txt->direction;
            d.opacity = st->opacity;
            // Hover fill behind each line of the link under the pointer (ADR-1616), from the
            // last frame's spans, drawn before the text so the glyphs stay on top.
            if (txt->rich && txt->link_hover.a > 0 && f.hover_link.text == e)
                for (const LinkSpan& l : f.links)
                    if (l.text == e && l.id == f.hover_link.id) {
                        const float pad = 2.0f * st->scale;
                        rect_item({l.rect.x - pad, l.rect.y, l.rect.w + 2 * pad, l.rect.h}, txt->link_hover, 3.0f * st->scale, math::Color{0, 0, 0, 0}, 0.0f);
                    }
            if (d.color.a > 0 || d.rich) out.push_back(std::move(d));
            // Focus ring around each line of the focused link (ADR-1461), from the last frame's spans.
            if (txt->rich && f.focus_link.text == e)
                for (const LinkSpan& l : f.links)
                    if (l.text == e && l.id == f.focus_link.id) {
                        const float pad = 2.0f * st->scale;
                        rect_item({l.rect.x - pad, l.rect.y, l.rect.w + 2 * pad, l.rect.h}, math::Color{0, 0, 0, 0}, 3.0f * st->scale, txt->color,
                                  std::max(1.0f, 1.5f * st->scale));
                    }
        }
    }
    apply_accessibility(scene, out); // text scale, subtitles, colour-vision filter (ADR-0609)
}

std::string format_count(float count) {
    if (!std::isfinite(count)) return count != count ? "nan" : (count > 0 ? "inf" : "-inf");
    if (count == 0) return "0"; // also -0
    char buf[64]; // fixed notation of the largest float is 39 digits
    const auto res = std::to_chars(buf, buf + sizeof buf, count, std::chars_format::fixed);
    return std::string(buf, res.ptr);
}

std::vector<std::pair<std::string, std::string>> parse_text_params(std::string_view params) {
    const auto trimmed = [](const std::string& v) {
        const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
        std::size_t b = 0, e = v.size();
        while (b < e && blank(v[b])) ++b;
        while (e > b && blank(v[e - 1])) --e;
        return v.substr(b, e - b);
    };
    std::vector<std::pair<std::string, std::string>> out;
    std::string name, value;
    bool in_value = false;
    const auto flush = [&] {
        if (in_value)
            if (std::string n = trimmed(name); !n.empty()) out.emplace_back(std::move(n), trimmed(value));
        name.clear();
        value.clear();
        in_value = false;
    };
    for (std::size_t i = 0; i < params.size(); ++i) {
        const char c = params[i];
        std::string& part = in_value ? value : name;
        if (c == '\\' && i + 1 < params.size() && (params[i + 1] == ';' || params[i + 1] == '=' || params[i + 1] == '\\'))
            part.push_back(params[++i]);
        else if (c == ';') flush();
        else if (c == '=' && !in_value) in_value = true;
        else part.push_back(c);
    }
    flush();
    return out;
}

std::string format_text_params(const std::vector<std::pair<std::string, std::string>>& params) {
    std::string out;
    const auto put = [&out](std::string_view v) {
        for (const char c : v) {
            if (c == ';' || c == '=' || c == '\\') out.push_back('\\');
            out.push_back(c);
        }
    };
    for (const auto& [name, value] : params) {
        if (!out.empty()) out += "; ";
        put(name);
        out.push_back('=');
        put(value);
    }
    return out;
}

std::string shown_text(const UiTextComponent& t, const Localization* loc) {
    return shown_text(KeyedText{t.text, t.key, t.plural, t.count, t.count_end, t.choice, t.params}, loc);
}

std::string shown_text(const gameplay::TextRenderComponent& t, const Localization* loc) {
    return shown_text(KeyedText{t.text, t.key, static_cast<TextCount>(t.plural), t.count, t.count_end, t.choice, t.params}, loc);
}

std::string shown_text(std::string_view text, std::string_view key, TextCount plural, float count, const Localization* loc) {
    return shown_text(KeyedText{.text = text, .key = key, .mode = plural, .count = count}, loc);
}

std::string shown_text(const KeyedText& k, const Localization* loc) {
    if (k.key.empty() || !loc) return std::string(k.text);
    const std::string* s = nullptr;
    switch (k.mode) {
    case TextCount::None: s = loc->find(k.key); break;
    case TextCount::Cardinal: s = loc->find_plural(k.key, static_cast<double>(k.count), PluralType::Cardinal); break;
    case TextCount::Ordinal: s = loc->find_plural(k.key, static_cast<double>(k.count), PluralType::Ordinal); break;
    case TextCount::Range:
        s = loc->find_plural_range(k.key, static_cast<double>(k.count), static_cast<double>(k.count_end));
        break;
    case TextCount::Select: s = loc->find_select(k.key, k.choice); break;
    }
    if (!s) return std::string(k.text);
    // A plain key without params is shown exactly as written, as before ADR-1574.
    if (k.mode == TextCount::None && k.params.empty()) return *s;
    const auto params = parse_text_params(k.params);
    const bool counted = k.mode == TextCount::Cardinal || k.mode == TextCount::Ordinal;
    const bool ranged = k.mode == TextCount::Range;
    const std::string n = counted || ranged ? format_count(k.count) : std::string();
    const std::string end = ranged ? format_count(k.count_end) : std::string();
    return format_text(*s, [&](std::string_view name) -> std::optional<std::string> {
        if (counted && name == "count") return n;
        if (ranged && name == "start") return n;
        if (ranged && name == "end") return end;
        for (const auto& [pn, pv] : params)
            if (pn == name) return pv;
        return std::nullopt;
    });
}

// ---- authoring helpers -------------------------------------------------------------------------------

Rect local_rect(const UiRectComponent& r, math::Vec2 parent_size) noexcept {
    return place(r, {0, 0, parent_size.x, parent_size.y}, 1.0f);
}

void set_local_rect(UiRectComponent& r, math::Vec2 parent_size, const Rect& rect) noexcept {
    // Inverse of place() at scale 1: width = span + size, pivot point = a0 + span * pivot + position.
    const auto axis = [](float span_total, float amin, float amax, float pivot, float x, float w, float& pos, float& size) {
        w = std::max(0.0f, w);
        const float a0 = span_total * amin, span = span_total * (amax - amin);
        size = w - span;
        pos = (x + pivot * w) - (a0 + span * pivot);
    };
    axis(parent_size.x, r.anchor_min.x, r.anchor_max.x, r.pivot.x, rect.x, rect.w, r.position.x, r.size.x);
    axis(parent_size.y, r.anchor_min.y, r.anchor_max.y, r.pivot.y, rect.y, rect.h, r.position.y, r.size.y);
}

void set_anchors(UiRectComponent& r, math::Vec2 parent_size, math::Vec2 anchor_min, math::Vec2 anchor_max,
                 math::Vec2 pivot) noexcept {
    const Rect keep = local_rect(r, parent_size);
    const auto c01 = [](math::Vec2 v) { return math::Vec2{std::clamp(v.x, 0.0f, 1.0f), std::clamp(v.y, 0.0f, 1.0f)}; };
    r.anchor_min = c01(anchor_min);
    r.anchor_max = c01(anchor_max);
    r.anchor_max = {std::max(r.anchor_max.x, r.anchor_min.x), std::max(r.anchor_max.y, r.anchor_min.y)};
    r.pivot = c01(pivot);
    set_local_rect(r, parent_size, keep);
}

Entity canvas_of(const Scene& scene, Entity e) {
    const ecs::World& w = scene.world();
    for (Entity c = e; !c.is_null() && w.alive(c);) {
        if (w.has<UiCanvasComponent>(c)) return c;
        const auto* h = w.get<scene::Hierarchy>(c);
        c = h ? h->parent : Entity{};
    }
    return {};
}

Entity parent_element(const Scene& scene, Entity e) {
    const ecs::World& w = scene.world();
    if (e.is_null() || !w.alive(e) || w.has<UiCanvasComponent>(e)) return {};
    const auto* h = w.get<scene::Hierarchy>(e);
    for (Entity c = h ? h->parent : Entity{}; !c.is_null();) {
        if (w.has<UiRectComponent>(c) || w.has<UiCanvasComponent>(c)) return c;
        const auto* ch = w.get<scene::Hierarchy>(c);
        c = ch ? ch->parent : Entity{};
    }
    return {};
}

bool placed_by_layout(const Scene& scene, Entity e) {
    const Entity p = parent_element(scene, e);
    return !p.is_null() && !scene.world().has<UiCanvasComponent>(p) && scene.world().has<UiLayoutComponent>(p) &&
           scene.world().has<UiRectComponent>(e);
}

std::optional<math::Vec2> parent_size(Scene& scene, Entity e) {
    const Entity p = parent_element(scene, e);
    if (p.is_null()) return std::nullopt;
    const auto* st = scene.world().get<UiStateComponent>(p);
    if (!st || st->scale <= 0.0f) return std::nullopt;
    return math::Vec2{st->rect.w / st->scale, st->rect.h / st->scale};
}

} // namespace gamut::gameui
