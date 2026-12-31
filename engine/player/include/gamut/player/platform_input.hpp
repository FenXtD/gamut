// SPDX-License-Identifier: Apache-2.0
// Adapts the platform input snapshot to the platform-independent gameplay::InputSource used by
// systems and scripts. Shared by the player and the editor's play mode.
#pragma once
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/platform/platform.hpp"

#include <functional>

static_assert(static_cast<int>(gamut::platform::GamepadButton::Count) == gamut::gameplay::kGamepadButtonCount);
static_assert(static_cast<int>(gamut::platform::GamepadAxis::Count) == gamut::gameplay::kGamepadAxisCount);
static_assert(gamut::platform::InputState::kMaxGamepads == gamut::gameplay::kMaxGamepads);

namespace gamut::player {

class PlatformInput final : public gameplay::InputSource {
public:
    explicit PlatformInput(const platform::InputState& state) : state_(&state) {}
    // When disabled (e.g. the editor viewport is not focused) every query reports no input.
    void set_enabled(bool enabled) noexcept { enabled_ = enabled; }
    // Mouse coordinates are reported relative to this origin (e.g. the viewport's top-left).
    void set_mouse_origin(math::Vec2 origin) noexcept { origin_ = origin; }
    // Multiplies positions and deltas after the origin is removed: the editor's game view shows a
    // fixed-resolution image scaled to fit, so the game still sees its own pixel coordinates.
    void set_mouse_scale(math::Vec2 scale) noexcept { scale_ = scale; }
    // A game position back in the platform's mouse coordinates (the inverse of the two above).
    [[nodiscard]] math::Vec2 to_platform(math::Vec2 game) const noexcept {
        return {game.x / (scale_.x != 0 ? scale_.x : 1.0f) + origin_.x, game.y / (scale_.y != 0 ? scale_.y : 1.0f) + origin_.y};
    }
    // The platform whose system clipboard text fields copy to and paste from (none: no clipboard).
    void set_clipboard_platform(platform::Platform* platform) noexcept { platform_ = platform; }
    // The headset state the player keeps current, and where script haptics go (ADR-2450).
    void set_xr(const gameplay::XrState* state, std::function<void(int, float, float)> vibrate) {
        xr_ = state;
        vibrate_ = std::move(vibrate);
    }
    const gameplay::XrState* xr() const override { return enabled_ ? xr_ : nullptr; }
    void xr_vibrate(int hand, float amplitude, float seconds) const override {
        if (enabled_ && vibrate_) vibrate_(hand, amplitude, seconds);
    }

    bool key_down(std::string_view key) const override { return enabled_ && state_->key_down(lookup(key)); }
    bool key_pressed(std::string_view key) const override { return enabled_ && state_->key_pressed(lookup(key)); }
    bool key_released(std::string_view key) const override { return enabled_ && state_->key_released(lookup(key)); }
    bool mouse_down(int button) const override { return enabled_ && valid(button) && state_->mouse_down(button_of(button)); }
    bool mouse_pressed(int button) const override {
        return enabled_ && valid(button) && state_->mouse_pressed(button_of(button));
    }
    math::Vec2 mouse_position() const override {
        const math::Vec2 p = state_->mouse_position() - origin_;
        return {p.x * scale_.x, p.y * scale_.y};
    }
    math::Vec2 mouse_delta() const override {
        if (!enabled_) return {};
        const math::Vec2 d = state_->mouse_delta();
        return {d.x * scale_.x, d.y * scale_.y};
    }
    float mouse_wheel() const override { return enabled_ ? state_->wheel() : 0.0f; }
    bool mouse_released(int button) const override {
        return enabled_ && valid(button) && state_->mouse_released(button_of(button));
    }
    bool gamepad_connected(int pad) const override { return enabled_ && pad_ok(pad) && state_->gamepad(idx(pad)).connected; }
    bool gamepad_button(int pad, int button, bool previous = false) const override {
        if (!enabled_ || !pad_ok(pad) || button < 0 || button >= gameplay::kGamepadButtonCount) return false;
        const auto b = static_cast<platform::GamepadButton>(button);
        return previous ? state_->gamepad_button_prev(idx(pad), b)
                        : state_->gamepad(idx(pad)).buttons[static_cast<std::size_t>(button)];
    }
    float gamepad_axis(int pad, int axis, bool previous = false) const override {
        if (!enabled_ || !pad_ok(pad) || axis < 0 || axis >= gameplay::kGamepadAxisCount) return 0;
        const auto a = static_cast<platform::GamepadAxis>(axis);
        return previous ? state_->gamepad_axis_prev(idx(pad), a) : state_->gamepad(idx(pad)).axes[static_cast<std::size_t>(axis)];
    }

    std::string_view text_input() const override { return enabled_ ? std::string_view(state_->text_input()) : std::string_view{}; }
    std::string_view text_composition() const override {
        return enabled_ ? std::string_view(state_->composition()) : std::string_view{};
    }
    std::size_t text_composition_cursor() const override { return enabled_ ? state_->composition_cursor() : 0; }

    std::string clipboard_text() const override { return enabled_ && platform_ ? platform_->clipboard() : std::string{}; }
    void set_clipboard_text(std::string_view utf8) const override {
        if (enabled_ && platform_) platform_->set_clipboard(std::string(utf8));
    }

    int touch_count() const override { return enabled_ ? static_cast<int>(state_->touches().size()) : 0; }
    gameplay::Touch touch(int i) const override {
        if (i < 0 || i >= touch_count()) return {};
        const auto& t = state_->touches()[static_cast<std::size_t>(i)];
        return {t.id, t.position, t.pressure};
    }

private:
    const gameplay::XrState* xr_{nullptr};
    std::function<void(int, float, float)> vibrate_;
    // Unknown names map to Key::Unknown, which is never down.
    static platform::Key lookup(std::string_view key) noexcept { return platform::key_from_name(key); }
    static bool valid(int b) noexcept { return b >= 0 && b < 3; }
    static bool pad_ok(int p) noexcept { return p >= 0 && p < static_cast<int>(platform::InputState::kMaxGamepads); }
    static std::size_t idx(int p) noexcept { return static_cast<std::size_t>(p); }
    // Script button numbering: 0 left, 1 middle, 2 right (matches platform::MouseButton order).
    static platform::MouseButton button_of(int b) noexcept { return static_cast<platform::MouseButton>(b); }
    const platform::InputState* state_;
    platform::Platform* platform_{nullptr};
    math::Vec2 origin_{};
    math::Vec2 scale_{1.0f, 1.0f};
    bool enabled_{true};
};

} // namespace gamut::player
