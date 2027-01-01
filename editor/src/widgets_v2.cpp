// SPDX-License-Identifier: Apache-2.0
// Studio 2 design system (ADR-0450): property rows with the label on the left, component cards,
// tiles, segmented controls and switches. Colours come from gamut/ui/style.hpp only.
#include "widgets.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace gamut::editor::kit {

namespace tk = ui::tokens;

namespace {
int g_props_depth = 0;
std::array<std::string, 16> g_prop_ring;
std::size_t g_prop_next = 0;

const char* keep_label(std::string s) {
    std::string& slot = g_prop_ring[g_prop_next++ % g_prop_ring.size()];
    slot = std::move(s);
    return slot.c_str();
}

bool contains(std::string_view hay, std::string_view needle) noexcept { return hay.find(needle) != std::string_view::npos; }
} // namespace

void begin_props() { ++g_props_depth; }
void end_props() {
    if (g_props_depth > 0) --g_props_depth;
}
bool in_props() noexcept { return g_props_depth > 0; }

const char* prop(const char* label) {
    if (g_props_depth <= 0 || !label) return label;
    const std::string_view full(label);
    if (full.starts_with("##")) return label; // already hidden: nothing to show on the left
    const char* end = ImGui::FindRenderedTextEnd(label);
    const std::string_view shown(label, static_cast<std::size_t>(end - label));
    const float avail = ImGui::GetContentRegionAvail().x;
    // Labels get ~55 % (Unreal's Details split) but values never shrink below one usable field.
    const float col = std::clamp(std::round(avail - std::max(96.0f, avail * 0.45f)), 88.0f, 240.0f);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float h = ImGui::GetFrameHeight();
    const float ty = p.y + (h - ImGui::GetTextLineHeight()) * 0.5f;
    const ImVec2 clip_max(p.x + col - tk::kSpace3, p.y + h);
    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), ImVec2(p.x, ty), clip_max, clip_max.x, shown.data(),
                              shown.data() + shown.size(), nullptr);
    const float text_w = ImGui::CalcTextSize(shown.data(), shown.data() + shown.size()).x;
    if (text_w > col - tk::kSpace3 && ImGui::IsMouseHoveringRect(p, clip_max))
        ImGui::SetTooltip("%.*s", static_cast<int>(shown.size()), shown.data());
    ImGui::SetCursorScreenPos(ImVec2(p.x + col, p.y));
    ImGui::SetNextItemWidth(-FLT_MIN);
    // Same ID as before: "###id" keeps its explicit ID, anything else hashes the full label.
    if (const auto pos = full.find("###"); pos != std::string_view::npos) return keep_label(std::string(full.substr(pos)));
    return keep_label("##" + std::string(full));
}

CategoryStyle category_style(std::string_view c) noexcept {
    if (contains(c, "Physics")) return {Icon::Physics, tk::kInfo};
    if (contains(c, "Render")) return {Icon::Light, tk::kWarning};
    if (contains(c, "Audio")) return {Icon::Audio, ImVec4(0.72f, 0.55f, 0.98f, 1.0f)};
    if (contains(c, "Anim") || contains(c, "Character")) return {Icon::Animation, ImVec4(0.40f, 0.86f, 0.84f, 1.0f)};
    if (contains(c, "AI") || contains(c, "Navigation")) return {Icon::Tree, ImVec4(0.55f, 0.85f, 0.40f, 1.0f)};
    if (contains(c, "UI")) return {Icon::Ui, ImVec4(0.95f, 0.55f, 0.75f, 1.0f)};
    if (contains(c, "Effects")) return {Icon::Particles, ImVec4(0.98f, 0.62f, 0.40f, 1.0f)};
    if (contains(c, "World") || contains(c, "Environment")) return {Icon::Globe, tk::kSuccess};
    if (contains(c, "Cinematic")) return {Icon::Sequence, ImVec4(0.85f, 0.75f, 0.45f, 1.0f)};
    if (contains(c, "Network")) return {Icon::Network, ImVec4(0.50f, 0.78f, 0.95f, 1.0f)};
    if (contains(c, "Script")) return {Icon::Script, tk::kSuccess};
    if (contains(c, "Gameplay")) return {Icon::Rocket, tk::kAccent};
    return {Icon::Cube, tk::kTextMuted};
}

bool component_card(const char* label, Icon ic, ImVec4 accent, bool* keep, std::string_view badge, bool default_open) {
    ImGui::Spacing();
    const ImGuiStyle& st = ImGui::GetStyle();
    const float ih = ImGui::GetTextLineHeight();
    // Room for the icon: the header's text is drawn by us, after the icon.
    const char* end = ImGui::FindRenderedTextEnd(label);
    const std::string id = std::string("##card_") + label;
    ImGui::PushStyleColor(ImGuiCol_Header, tk::kSurfaceRaised);
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, tk::kSurfaceHover);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, tk::kSurfaceActive);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(st.FramePadding.x, std::max(st.FramePadding.y, 5.0f)));
    const ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_AllowOverlap | (default_open ? ImGuiTreeNodeFlags_DefaultOpen : 0);
    const bool open = ImGui::CollapsingHeader(id.c_str(), keep, flags);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    {
        // Demo pointer target (ADR-0490): "card." + the component's id (after ###) or label.
        const std::string_view full(label);
        const auto hashes = full.find("###");
        const std::string_view key = hashes == std::string_view::npos ? std::string_view(label, static_cast<std::size_t>(end - label))
                                                                      : full.substr(hashes + 3);
        mark_anchor(("card." + std::string(key)).c_str());
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, ImVec2(a.x + 3.0f, b.y), ImGui::GetColorU32(accent), tk::kRadiusSmall, ImDrawFlags_RoundTopLeft | ImDrawFlags_RoundBottomLeft);
    const float x = a.x + st.FramePadding.x + ih + st.ItemInnerSpacing.x; // after the arrow
    const float y = a.y + (b.y - a.y - ih) * 0.5f;
    draw_icon(dl, ic, ImVec2(x, y), ih, ImGui::GetColorU32(accent));
    ImFont* bold = bold_font();
    const float tx = x + ih + st.ItemInnerSpacing.x;
    dl->AddText(bold ? bold : ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(tx, y), ImGui::GetColorU32(tk::kText), label, end);
    if (!badge.empty()) {
        const float w = ImGui::CalcTextSize(label, end).x;
        const ImVec2 bs = ImGui::CalcTextSize(badge.data(), badge.data() + badge.size());
        const ImVec2 ba(tx + w + tk::kSpace3, y - 1.0f), bb(ba.x + bs.x + tk::kSpace3 * 2, y + bs.y + 1.0f);
        if (bb.x < b.x - ImGui::GetFrameHeight() * 1.5f) {
            dl->AddRectFilled(ba, bb, ImGui::GetColorU32(ui::with_alpha(accent, 0.16f)), (bb.y - ba.y) * 0.5f);
            dl->AddText(ImVec2(ba.x + tk::kSpace3, y), ImGui::GetColorU32(ui::with_alpha(accent, 0.95f)), badge.data(),
                        badge.data() + badge.size());
        }
    }
    return open;
}

void section_label(std::string_view text) {
    ImGui::Spacing();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushStyleColor(ImGuiCol_Text, tk::kTextMuted);
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * tk::kTypeCaption);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopFont();
    ImGui::PopStyleColor();
    const float w = ImGui::GetContentRegionAvail().x;
    const float y = ImGui::GetItemRectMax().y + 2.0f;
    ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x, y), ImVec2(p.x + w, y), ImGui::GetColorU32(tk::kBorder));
    ImGui::Dummy(ImVec2(0, 3.0f));
}

namespace {
float chevron_size() { return std::round(ImGui::GetFontSize() * 0.42f); }

void draw_chevron(ImDrawList* dl, ImVec2 frame_min, ImVec2 frame_max, ImU32 col) {
    const float c = chevron_size();
    const float x = frame_max.x - ImGui::GetStyle().FramePadding.x - c;
    const float y = std::round((frame_min.y + frame_max.y) * 0.5f - c * 0.25f);
    const ImVec2 pts[3] = {ImVec2(x, y), ImVec2(x + c * 0.5f, y + c * 0.5f), ImVec2(x + c, y)};
    dl->AddPolyline(pts, 3, col, std::max(1.0f, ImGui::GetFontSize() / 11.0f));
}

void push_ghost_colors() {
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ui::with_alpha(tk::kSurfaceRaised, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, tk::kSurfaceHover);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, tk::kSurfaceActive);
    ImGui::PushStyleColor(ImGuiCol_Button, ui::with_alpha(tk::kSurfaceRaised, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, tk::kSurfaceHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, tk::kSurfaceActive);
}
} // namespace

float ghost_combo_width(const char* preview) {
    const char* end = ImGui::FindRenderedTextEnd(preview);
    return std::round(ImGui::CalcTextSize(preview, end).x + ImGui::GetStyle().FramePadding.x * 2.0f + chevron_size() + tk::kSpace3);
}

bool ghost_combo(const char* id, const char* preview, ImGuiComboFlags flags, float width) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = width > 0.0f ? width : ghost_combo_width(preview);
    ImGui::SetNextItemWidth(w);
    push_ghost_colors();
    ImDrawList* dl = ImGui::GetWindowDrawList(); // the bar's list: the popup draws into its own
    const bool open = ImGui::BeginCombo(id, preview, flags | ImGuiComboFlags_NoArrowButton);
    ImGui::PopStyleColor(6);
    draw_chevron(dl, p, ImVec2(p.x + w, p.y + ImGui::GetFrameHeight()), ImGui::GetColorU32(tk::kTextMuted));
    return open;
}

bool ghost_button(const char* label, bool chevron, float width) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const char* end = ImGui::FindRenderedTextEnd(label);
    const float text_w = ImGui::CalcTextSize(label, end).x;
    const float w = width > 0.0f ? width : std::round(text_w + ImGui::GetStyle().FramePadding.x * 2.0f + (chevron ? chevron_size() + tk::kSpace3 : 0.0f));
    push_ghost_colors();
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
    const bool clicked = ImGui::Button(label, ImVec2(w, 0.0f));
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(6);
    if (chevron) draw_chevron(ImGui::GetWindowDrawList(), p, ImVec2(p.x + w, p.y + ImGui::GetFrameHeight()), ImGui::GetColorU32(tk::kTextMuted));
    return clicked;
}

bool segmented(const char* id, int* value, const char* const* items, int count, float width) {
    if (count <= 0) return false;
    ImGui::PushID(id);
    const float total = width > 0 ? width : ImGui::GetContentRegionAvail().x;
    const float each = std::floor(total / static_cast<float>(count));
    bool changed = false;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(1.0f, 0.0f));
    for (int i = 0; i < count; ++i) {
        if (i) ImGui::SameLine();
        const bool on = *value == i;
        ImGui::PushStyleColor(ImGuiCol_Button, on ? tk::kAccentSubtle : tk::kSurfaceRaised);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, on ? tk::kAccentSoft : tk::kSurfaceHover);
        ImGui::PushStyleColor(ImGuiCol_Text, on ? tk::kText : tk::kTextMuted);
        ImGui::PushID(i);
        if (ImGui::Button(items[i], ImVec2(each, 0)) && !on) {
            *value = i;
            changed = true;
        }
        ImGui::PopID();
        ImGui::PopStyleColor(3);
    }
    ImGui::PopStyleVar();
    ImGui::PopID();
    return changed;
}

bool toggle(const char* label, bool* v) {
    const float h = ImGui::GetFrameHeight() * 0.78f, w = h * 1.8f;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float fh = ImGui::GetFrameHeight();
    const char* end = ImGui::FindRenderedTextEnd(label);
    const float tw = end > label ? ImGui::CalcTextSize(label, end).x + ImGui::GetStyle().ItemInnerSpacing.x : 0.0f;
    const bool clicked = ImGui::InvisibleButton(label, ImVec2(w + tw, fh));
    if (clicked) *v = !*v;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 a(p.x, p.y + (fh - h) * 0.5f), b(a.x + w, a.y + h);
    const ImVec4 track = *v ? tk::kAccent : (ImGui::IsItemHovered() ? tk::kSurfaceActive : tk::kSurfaceHover);
    dl->AddRectFilled(a, b, ImGui::GetColorU32(track), h * 0.5f);
    const float r = h * 0.5f - 2.0f;
    const float cx = *v ? b.x - h * 0.5f : a.x + h * 0.5f;
    dl->AddCircleFilled(ImVec2(cx, a.y + h * 0.5f), r, ImGui::GetColorU32(*v ? tk::kSurfaceBase : tk::kText));
    if (end > label)
        dl->AddText(ImVec2(b.x + ImGui::GetStyle().ItemInnerSpacing.x, p.y + (fh - ImGui::GetTextLineHeight()) * 0.5f),
                    ImGui::GetColorU32(tk::kText), label, end);
    return clicked;
}

bool tile(const char* id, Icon ic, std::string_view title, std::string_view caption, ImVec2 size, ImVec4 accent, bool selected) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 b(p.x + size.x, p.y + size.y);
    dl->AddRectFilled(p, b, ImGui::GetColorU32(hovered ? tk::kSurfaceHover : tk::kSurfaceRaised), tk::kRadiusLarge);
    if (selected || hovered)
        dl->AddRect(p, b, ImGui::GetColorU32(selected ? accent : ui::with_alpha(accent, 0.55f)), tk::kRadiusLarge,
                    selected ? 2.0f : 1.0f);
    const float ih = std::round(std::min(size.x * 0.34f, size.y * 0.38f));
    const ImVec2 ip(p.x + (size.x - ih) * 0.5f, p.y + tk::kSpace4);
    dl->AddCircleFilled(ImVec2(ip.x + ih * 0.5f, ip.y + ih * 0.5f), ih * 0.72f, ImGui::GetColorU32(ui::with_alpha(accent, 0.14f)));
    draw_icon(dl, ic, ip, ih, ImGui::GetColorU32(accent));
    const float lh = ImGui::GetTextLineHeight();
    float ty = ip.y + ih + tk::kSpace4;
    const auto centred = [&](std::string_view s, ImVec4 col, float scale) {
        ImFont* f = ImGui::GetFont();
        const float fs = ImGui::GetFontSize() * scale;
        const float maxw = size.x - tk::kSpace3 * 2;
        // Too long for the tile: cut at a word (or character) and end with "..." instead of
        // clipping mid-letter; the tooltip shows the whole caption.
        std::string cut;
        const char* const text = s.data(); // with explicit ends below: s need not be null-terminated
        if (f->CalcTextSizeA(fs, FLT_MAX, 0.0f, text, text + s.size()).x > maxw) {
            const float dots = f->CalcTextSizeA(fs, FLT_MAX, 0.0f, "...").x;
            std::size_t n = s.size();
            while (n > 0 && f->CalcTextSizeA(fs, FLT_MAX, 0.0f, text, text + n).x + dots > maxw) --n;
            while (n > 0 && n < s.size() && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n; // UTF-8
            std::size_t sp = s.substr(0, n).find_last_of(' ');
            if (sp != std::string_view::npos && sp > n / 2) n = sp;
            while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == ',')) --n;
            cut.assign(s.substr(0, n));
            cut += "...";
            s = cut;
        }
        ImVec2 ts = f->CalcTextSizeA(fs, FLT_MAX, 0.0f, s.data(), s.data() + s.size());
        const float x = p.x + std::max(tk::kSpace3, (size.x - std::min(ts.x, maxw)) * 0.5f);
        const ImVec4 clip(p.x + tk::kSpace3, ty, p.x + size.x - tk::kSpace3, ty + fs + 2);
        dl->AddText(f, fs, ImVec2(x, ty), ImGui::GetColorU32(col), s.data(), s.data() + s.size(), 0.0f, &clip);
        ty += fs + 2.0f;
    };
    centred(title, tk::kText, 1.0f);
    if (!caption.empty() && ty + lh * 0.87f <= b.y - 2.0f) centred(caption, tk::kTextMuted, tk::kTypeCaption);
    if (hovered && !caption.empty()) ImGui::SetTooltip("%.*s", static_cast<int>(caption.size()), caption.data());
    return clicked;
}

void status_dot(std::string_view text, ImVec4 color) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float lh = ImGui::GetTextLineHeight();
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + lh * 0.3f, p.y + lh * 0.55f), lh * 0.22f, ImGui::GetColorU32(color));
    ImGui::Dummy(ImVec2(lh * 0.7f, lh));
    ImGui::SameLine(0, 2.0f);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
}

} // namespace gamut::editor::kit
