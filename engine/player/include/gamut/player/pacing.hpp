// SPDX-License-Identifier: Apache-2.0
// Desktop window activity and background frame pacing for the player (ADR-1525).
#pragma once

#include "gamut/platform/platform.hpp"

#include <algorithm>

namespace gamut::player {

// Rate the player loop keeps while its window shows nothing (minimised, hidden or fully
// covered) and the project sets no background rate: there is nothing to present and vsync no
// longer paces the loop, so without a cap it would spin a core simulating tiny frames.
inline constexpr int kHiddenWindowFps = 30;

// Tracks whether the player's window has focus and whether it can be seen.
//  - visible(): false while the window is minimised, hidden or occluded (SDL reports a window
//    covered by others on some systems); the player then skips rendering.
//  - frame_period(): the seconds each loop iteration should take. In the foreground it is the
//    game's own period (0 = uncapped). Unfocused, `background_fps` > 0 caps it at that rate (a
//    longer period never shortens). Not visible, it is at most 1 / background_fps, or
//    1 / kHiddenWindowFps when background_fps is 0, because vsync no longer paces anything.
class WindowActivity {
public:
    // Returns true when the event changed focus or visibility.
    bool on_event(platform::EventType type) noexcept {
        const bool f = focused_, v = visible();
        switch (type) {
        case platform::EventType::WindowFocusGained: focused_ = true; break;
        case platform::EventType::WindowFocusLost: focused_ = false; break;
        case platform::EventType::WindowMinimized: minimized_ = true; break;
        case platform::EventType::WindowRestored: minimized_ = false; break;
        case platform::EventType::WindowHidden: hidden_ = true; break;
        case platform::EventType::WindowShown: hidden_ = false; break;
        case platform::EventType::WindowOccluded: occluded_ = true; break;
        case platform::EventType::WindowExposed:
            // Exposed means the window needs drawing again, so it is on screen.
            occluded_ = false;
            minimized_ = false;
            break;
        default: break;
        }
        return f != focused_ || v != visible();
    }
    [[nodiscard]] bool focused() const noexcept { return focused_; }
    [[nodiscard]] bool visible() const noexcept { return !minimized_ && !hidden_ && !occluded_; }
    [[nodiscard]] bool minimized() const noexcept { return minimized_; }

    [[nodiscard]] double frame_period(double foreground_period, int background_fps) const noexcept {
        const double fg = std::max(foreground_period, 0.0);
        if (!visible()) {
            const int fps = background_fps > 0 ? std::min(background_fps, kHiddenWindowFps) : kHiddenWindowFps;
            return std::max(fg, 1.0 / static_cast<double>(fps));
        }
        if (!focused_ && background_fps > 0) return std::max(fg, 1.0 / static_cast<double>(background_fps));
        return fg;
    }

private:
    bool focused_{true};
    bool minimized_{false};
    bool hidden_{false};
    bool occluded_{false};
};

} // namespace gamut::player
