// SPDX-License-Identifier: Apache-2.0
// Game view sizes (ADR-0511): while playing, the viewport can letterbox to an aspect
// ratio or render a fixed resolution scaled to fit, so a phone-portrait or 4K layout can be
// checked without exporting. Edit mode always fills the panel. Device sizes (ADR-1155) add an
// orientation, the device frame over the image and simulated safe insets for the game UI.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/ui/style.hpp"

#include <imgui.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <format>
#include <utility>

namespace gamut::editor {

GameViewFit fit_game_view(const GameViewSize& size, float avail_w, float avail_h) noexcept {
    GameViewFit f;
    avail_w = std::max(avail_w, 1.0f);
    avail_h = std::max(avail_h, 1.0f);
    if (size.width == 0 || size.height == 0) {
        f.render_w = static_cast<std::uint32_t>(avail_w);
        f.render_h = static_cast<std::uint32_t>(avail_h);
        f.w = avail_w;
        f.h = avail_h;
        return f;
    }
    const float aspect = static_cast<float>(size.width) / static_cast<float>(size.height);
    // The largest rectangle of that shape inside the panel, centred.
    float w = avail_w, h = avail_w / aspect;
    if (h > avail_h) {
        h = avail_h;
        w = avail_h * aspect;
    }
    w = std::max(1.0f, std::floor(w));
    h = std::max(1.0f, std::floor(h));
    f.w = w;
    f.h = h;
    f.x = std::floor((avail_w - w) * 0.5f);
    f.y = std::floor((avail_h - h) * 0.5f);
    if (size.aspect_only) {
        f.render_w = static_cast<std::uint32_t>(w);
        f.render_h = static_cast<std::uint32_t>(h);
    } else {
        f.render_w = size.width;
        f.render_h = size.height;
    }
    return f;
}

GameViewSize oriented_game_view_size(const GameViewSize& size, bool landscape) noexcept {
    GameViewSize r = size;
    if (landscape && size.device >= 0) std::swap(r.width, r.height);
    return r;
}

DeviceInsets game_view_safe_insets(const GameViewSize& size, bool landscape) noexcept {
    if (size.device < 0 || static_cast<std::size_t>(size.device) >= std::size(kDeviceProfiles)) return {};
    const DeviceProfile& d = kDeviceProfiles[static_cast<std::size_t>(size.device)];
    return landscape ? d.landscape : d.portrait;
}

void sanitize_cutout(CustomDevice& d) noexcept {
    const auto fin = [](float v) { return std::isfinite(v) ? v : 0.0f; };
    const float w = static_cast<float>(d.width), h = static_cast<float>(d.height);
    d.cutout_w = std::clamp(fin(d.cutout_w), 0.0f, w);
    d.cutout_h = std::clamp(fin(d.cutout_h), 0.0f, h);
    d.cutout_x = std::clamp(fin(d.cutout_x), 0.0f, w - d.cutout_w);
    d.cutout_y = std::clamp(fin(d.cutout_y), 0.0f, h - d.cutout_h);
    if (d.cutout == CutoutShape::Circle) d.cutout_h = d.cutout_w = std::min(d.cutout_w, h - d.cutout_y);
    if (d.cutout != CutoutShape::Pill && d.cutout != CutoutShape::Circle) d.cutout = CutoutShape::None;
    if (d.cutout == CutoutShape::None || d.cutout_w <= 0 || d.cutout_h <= 0) {
        d.cutout = CutoutShape::None;
        d.cutout_x = d.cutout_y = d.cutout_w = d.cutout_h = 0;
    }
}

GameViewSize Editor::game_view_size_at(std::size_t index) const noexcept {
    if (index < std::size(kGameViewSizes)) return kGameViewSizes[index];
    const std::size_t k = index - std::size(kGameViewSizes);
    if (k >= custom_devices_.size()) return kGameViewSizes[0];
    const CustomDevice& d = custom_devices_[k];
    return {d.name.c_str(), d.width, d.height, false, static_cast<std::int8_t>(std::size(kDeviceProfiles) + k)};
}

const DeviceProfile* Editor::device_profile(int device) const noexcept {
    if (device < 0) return nullptr;
    const auto i = static_cast<std::size_t>(device);
    if (i < std::size(kDeviceProfiles)) return &kDeviceProfiles[i];
    const std::size_t k = i - std::size(kDeviceProfiles);
    return k < custom_profiles_.size() ? &custom_profiles_[k] : nullptr;
}

GameViewSize Editor::current_game_view_size() const noexcept {
    return oriented_game_view_size(game_view_size_at(std::min(game_view_size_, game_view_size_count() - 1)), game_view_landscape_);
}

const DeviceProfile* Editor::game_view_device() const noexcept { return device_profile(current_game_view_size().device); }

DeviceInsets Editor::game_view_device_insets() const noexcept {
    const DeviceProfile* d = game_view_device();
    if (!d) return {};
    return game_view_landscape_ ? d->landscape : d->portrait;
}

void Editor::rebuild_custom_profiles() {
    custom_profiles_.clear();
    for (const CustomDevice& d : custom_devices_)
        custom_profiles_.push_back({d.name.c_str(), d.width, d.height, d.pixel_ratio, d.portrait, d.landscape, d.corner_radius,
                                    d.cutout, d.cutout_x, d.cutout_y, d.cutout_w, d.cutout_h});
}

std::optional<std::size_t> Editor::add_custom_device(CustomDevice device) {
    while (!device.name.empty() && std::isspace(static_cast<unsigned char>(device.name.back()))) device.name.pop_back();
    while (!device.name.empty() && std::isspace(static_cast<unsigned char>(device.name.front()))) device.name.erase(device.name.begin());
    if (device.name.empty() || device.width == 0 || device.height == 0) return std::nullopt;
    device.width = std::min<std::uint32_t>(device.width, 16384);
    device.height = std::min<std::uint32_t>(device.height, 16384);
    device.pixel_ratio = std::clamp(device.pixel_ratio, 0.5f, 8.0f);
    sanitize_cutout(device); // ADR-1638
    const std::string selected = game_view_size_at(game_view_size_).name;
    std::size_t k = 0;
    while (k < custom_devices_.size() && custom_devices_[k].name != device.name) ++k;
    if (k == custom_devices_.size()) {
        if (custom_devices_.size() >= kMaxCustomDevices) return std::nullopt;
        custom_devices_.push_back(std::move(device));
    } else {
        custom_devices_[k] = std::move(device);
    }
    rebuild_custom_profiles();
    for (std::size_t i = 0; i < game_view_size_count(); ++i) // names moved; keep the selection
        if (selected == game_view_size_at(i).name) game_view_size_ = i;
    save_preferences();
    return std::size(kGameViewSizes) + k;
}

bool Editor::remove_custom_device(std::size_t position) {
    if (position >= custom_devices_.size()) return false;
    const std::size_t index = std::size(kGameViewSizes) + position;
    custom_devices_.erase(custom_devices_.begin() + static_cast<std::ptrdiff_t>(position));
    rebuild_custom_profiles();
    if (game_view_size_ == index) game_view_size_ = 0;
    else if (game_view_size_ > index) --game_view_size_;
    save_preferences();
    return true;
}

void Editor::set_game_view_landscape(bool landscape) {
    if (landscape == game_view_landscape_) return;
    game_view_landscape_ = landscape;
    save_preferences();
}

void Editor::set_device_frame_visible(bool visible) {
    if (visible == device_frame_visible_) return;
    device_frame_visible_ = visible;
    save_preferences();
}

void Editor::set_game_view_size(std::size_t index) {
    if (index >= game_view_size_count() || index == game_view_size_) return;
    game_view_size_ = index;
    save_preferences();
}

void Editor::draw_add_device_popup() {
    if (!ImGui::BeginPopupModal("Add Device", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::TextColored(ui::tokens::kTextMuted, "Sizes are in physical pixels, held upright (portrait).");
    char name[96];
    std::snprintf(name, sizeof name, "%s", new_device_.name.c_str());
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
    if (ImGui::InputText("Name", name, sizeof name)) new_device_.name = name;
    int wh[2] = {static_cast<int>(new_device_.width), static_cast<int>(new_device_.height)};
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
    if (ImGui::InputInt2("Width x height", wh)) {
        new_device_.width = static_cast<std::uint32_t>(std::clamp(wh[0], 1, 16384));
        new_device_.height = static_cast<std::uint32_t>(std::clamp(wh[1], 1, 16384));
    }
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
    ImGui::DragFloat("Pixel ratio", &new_device_.pixel_ratio, 0.05f, 0.5f, 8.0f, "%.3g");
    kit::tooltip("Pixels per point (2 or 3 on most phones)");
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
    ImGui::DragFloat("Corner radius", &new_device_.corner_radius, 1.0f, 0.0f, 400.0f, "%.0f px");
    ImGui::SeparatorText("Cutout");
    static constexpr const char* kCutouts[] = {"None", "Notch (pill)", "Camera hole (circle)"};
    int shape = static_cast<int>(new_device_.cutout);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
    if (ImGui::Combo("Shape", &shape, kCutouts, 3)) {
        new_device_.cutout = static_cast<CutoutShape>(shape);
        if (new_device_.cutout != CutoutShape::None && new_device_.cutout_w <= 0) { // a starting size, centred at the top
            const float w = static_cast<float>(new_device_.width);
            new_device_.cutout_w = new_device_.cutout == CutoutShape::Pill ? std::round(w * 0.3f) : std::round(w * 0.07f);
            new_device_.cutout_h = new_device_.cutout == CutoutShape::Pill ? std::round(new_device_.cutout_w * 0.3f) : new_device_.cutout_w;
            new_device_.cutout_x = std::round((w - new_device_.cutout_w) * 0.5f);
            new_device_.cutout_y = std::round(w * 0.03f);
        }
    }
    kit::tooltip("A notch or front camera hole drawn by the device frame; set the safe area to keep the UI clear of it");
    if (new_device_.cutout != CutoutShape::None) {
        float pos[2] = {new_device_.cutout_x, new_device_.cutout_y};
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
        if (ImGui::DragFloat2("Position", pos, 1.0f, 0.0f, 16384.0f, "%.0f")) {
            new_device_.cutout_x = pos[0];
            new_device_.cutout_y = pos[1];
        }
        kit::tooltip("Top-left corner in pixels while upright");
        if (new_device_.cutout == CutoutShape::Circle) {
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
            if (ImGui::DragFloat("Diameter", &new_device_.cutout_w, 1.0f, 1.0f, 2000.0f, "%.0f px")) new_device_.cutout_h = new_device_.cutout_w;
        } else {
            float sz[2] = {new_device_.cutout_w, new_device_.cutout_h};
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
            if (ImGui::DragFloat2("Size", sz, 1.0f, 1.0f, 4000.0f, "%.0f")) {
                new_device_.cutout_w = sz[0];
                new_device_.cutout_h = sz[1];
            }
        }
    }
    ImGui::SeparatorText("Safe area");
    const auto insets = [](const char* id, DeviceInsets& in) {
        float v[4] = {in.left, in.top, in.right, in.bottom};
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
        if (ImGui::DragFloat4(id, v, 1.0f, 0.0f, 2000.0f, "%.0f")) in = {v[0], v[1], v[2], v[3]};
    };
    insets("Portrait", new_device_.portrait);
    kit::tooltip("Left, top, right and bottom insets in pixels while upright");
    insets("Landscape", new_device_.landscape);
    kit::tooltip("Left, top, right and bottom insets in pixels when turned (camera on the left)");
    ImGui::Spacing();
    if (ImGui::Button("Save", ImVec2(110, 0))) {
        if (auto i = add_custom_device(new_device_)) {
            set_game_view_size(*i);
            ImGui::CloseCurrentPopup();
        } else {
            notify("A device needs a name and a size (up to 64 devices).", true);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(110, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

float Editor::game_view_picker_width() const {
    // A device adds the Rotate and Frame buttons after the size combo.
    const float extra = game_view_device() ? ImGui::GetFrameHeight() * 2.0f + ImGui::GetStyle().ItemSpacing.x * 2.0f : 0.0f;
    return ImGui::GetFontSize() * 9.0f + ui::tokens::kSpace3 + extra;
}

void Editor::draw_game_view_size_picker(float x, float y) {
    // Drawn last in the Viewport window, over the toolbar band. The cursor is not moved back
    // afterwards: putting it below the viewport image with no item after it trips ImGui's
    // "SetCursorPos() to extend boundaries" check when the window ends (debug builds abort).
    ImGui::SetCursorScreenPos(ImVec2(x, y));
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.0f);
    const GameViewSize cur = game_view_size_at(std::min(game_view_size_, game_view_size_count() - 1));
    const std::string label = game_view_size_ == 0 ? std::string("Free size") : std::string(cur.name);
    bool add_device = false;
    std::optional<std::size_t> remove;
    if (ImGui::BeginCombo("##game_view_size", label.c_str(), ImGuiComboFlags_HeightLarge)) {
        for (std::size_t i = 0; i < std::size(kGameViewSizes); ++i) {
            if (i == 1 || i == 8) ImGui::Separator(); // free | aspect ratios | resolutions | devices
            if (i == kFirstDeviceGameViewSize) {
                ImGui::Separator();
                ImGui::TextDisabled("Devices");
            }
            if (ImGui::Selectable(kGameViewSizes[i].name, i == game_view_size_)) set_game_view_size(i);
        }
        if (!custom_devices_.empty()) {
            ImGui::Separator();
            ImGui::TextDisabled("Your devices");
        }
        for (std::size_t k = 0; k < custom_devices_.size(); ++k) {
            const std::size_t i = std::size(kGameViewSizes) + k;
            ImGui::PushID(static_cast<int>(k));
            if (ImGui::Selectable(custom_devices_[k].name.c_str(), i == game_view_size_)) set_game_view_size(i);
            if (ImGui::BeginPopupContextItem("##custom_device")) {
                if (ImGui::MenuItem("Edit...")) {
                    new_device_ = custom_devices_[k];
                    add_device = true;
                }
                if (ImGui::MenuItem("Remove")) remove = k;
                ImGui::EndPopup();
            }
            kit::tooltip("Right-click to edit or remove this device");
            ImGui::PopID();
        }
        ImGui::Separator();
        if (ImGui::Selectable("Add Device...")) {
            new_device_ = CustomDevice{};
            new_device_.name = "My phone";
            add_device = true;
        }
        ImGui::EndCombo();
    }
    if (remove) (void)remove_custom_device(*remove);
    if (add_device) ImGui::OpenPopup("Add Device");
    draw_add_device_popup();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
        std::string tip = "Game view size while playing: an aspect ratio letterboxes the view, a resolution renders "
                          "exactly that many pixels and shrinks or enlarges the image to fit.";
        if (game_view_sized())
            tip += std::format("\nNow {} x {} pixels.", viewport_w_, viewport_h_);
        kit::tooltip(tip.c_str());
    }
    if (!game_view_device()) return;
    ImGui::SameLine();
    if (ImGui::Button(game_view_landscape_ ? "L##device_rotate" : "P##device_rotate", ImVec2(ImGui::GetFrameHeight(), 0)))
        set_game_view_landscape(!game_view_landscape_);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
        kit::tooltip(game_view_landscape_ ? "Landscape. Click to turn the device to portrait."
                                          : "Portrait. Click to turn the device to landscape.");
    ImGui::SameLine();
    bool frame = device_frame_visible_;
    if (ImGui::Checkbox("##device_frame", &frame)) set_device_frame_visible(frame);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
        kit::tooltip("Device frame: rounded corners, the notch or camera cutout, and the safe area outline.");
}

void Editor::draw_device_frame(math::Vec2 image_min, math::Vec2 image_size) {
    const DeviceProfile* d = game_view_device();
    if (!d || !device_frame_visible_) return;
    const GameViewSize size = current_game_view_size();
    const bool land = game_view_landscape_;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // Device pixels to screen: the image shows size.width x size.height device pixels.
    const float k = image_size.x / std::max(1.0f, static_cast<float>(size.width));
    const ImU32 black = IM_COL32(0, 0, 0, 255);
    const ImVec2 p0(image_min.x, image_min.y), p1(image_min.x + image_size.x, image_min.y + image_size.y);
    // Rounded corners: fill what lies outside the quarter circles with the bezel colour.
    if (const float r = d->corner_radius * k; r > 1.0f) {
        constexpr int kSegments = 12;
        const ImVec2 corners[4] = {p0, {p1.x, p0.y}, p1, {p0.x, p1.y}};
        const ImVec2 centres[4] = {{p0.x + r, p0.y + r}, {p1.x - r, p0.y + r}, {p1.x - r, p1.y - r}, {p0.x + r, p1.y - r}};
        constexpr float kPi = 3.14159265f;
        for (int c = 0; c < 4; ++c) {
            const float a0 = kPi + static_cast<float>(c) * kPi * 0.5f;
            for (int i = 0; i < kSegments; ++i) {
                const float t0 = a0 + kPi * 0.5f * static_cast<float>(i) / kSegments;
                const float t1 = a0 + kPi * 0.5f * static_cast<float>(i + 1) / kSegments;
                dl->AddTriangleFilled(corners[c], ImVec2(centres[c].x + std::cos(t0) * r, centres[c].y + std::sin(t0) * r),
                                      ImVec2(centres[c].x + std::cos(t1) * r, centres[c].y + std::sin(t1) * r), black);
            }
        }
    }
    // The cutout, turned with the device: portrait (x, y) lands at (H - y - h, x) in landscape,
    // so the top edge (and the camera) ends up on the right, as the insets say.
    if (d->cutout != CutoutShape::None) {
        float x = d->cutout_x, y = d->cutout_y, w = d->cutout_w, h = d->cutout_h;
        if (land) {
            const float nx = static_cast<float>(d->height) - y - h, ny = x;
            x = nx;
            y = ny;
            std::swap(w, h);
        }
        const ImVec2 a(p0.x + x * k, p0.y + y * k), b(p0.x + (x + w) * k, p0.y + (y + h) * k);
        if (d->cutout == CutoutShape::Circle)
            dl->AddCircleFilled(ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f), std::min(b.x - a.x, b.y - a.y) * 0.5f, black, 24);
        else
            dl->AddRectFilled(a, b, black, std::min(b.x - a.x, b.y - a.y) * 0.5f);
    }
    // Safe area outline.
    const DeviceInsets in = game_view_safe_insets(size, land);
    if (in.left > 0 || in.top > 0 || in.right > 0 || in.bottom > 0) {
        const ImVec2 s0(p0.x + in.left * k, p0.y + in.top * k), s1(p1.x - in.right * k, p1.y - in.bottom * k);
        dl->AddRect(s0, s1, ImGui::GetColorU32(ui::with_alpha(ui::tokens::kInfo, 0.8f)), 0.0f, 1.0f);
    }
}

} // namespace gamut::editor
