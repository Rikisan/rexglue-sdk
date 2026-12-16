#pragma once
/**
 * @file        rex/ui/shader_compile_activity.h
 * @brief       Whether shaders a frame needs are being made, for the shader compilation indicator
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <chrono>
#include <functional>
#include <optional>

namespace rex::ui {

// Turns per-frame reports into whether to show the indicator: only once making shaders has lasted
// kShowAfter (single shaders made between frames stay unnoticed), at least kMinShown once shown,
// and gaps up to kGap between busy frames count as busy.
class ShaderCompileFilter {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr std::chrono::milliseconds kShowAfter{500};
  static constexpr std::chrono::milliseconds kMinShown{1500};
  static constexpr std::chrono::milliseconds kGap{300};

  bool Update(Clock::time_point now, bool busy) {
    if (busy) {
      if (!busy_since_ || now - last_busy_ > kGap) {
        busy_since_ = now;
      }
      last_busy_ = now;
    }
    const bool recently_busy = busy_since_ && now - last_busy_ <= kGap;
    if (!shown_) {
      if (recently_busy && now - *busy_since_ >= kShowAfter) {
        shown_ = true;
        shown_since_ = now;
      }
    } else if (!recently_busy && now - shown_since_ >= kMinShown) {
      shown_ = false;
    }
    if (!recently_busy) {
      busy_since_.reset();
    }
    return shown_;
  }

 private:
  std::optional<Clock::time_point> busy_since_;
  Clock::time_point last_busy_{};
  Clock::time_point shown_since_{};
  bool shown_ = false;
};

// The thread producing guest frames, once a frame: whether shaders or pipelines are being made
// (asynchronously) for the game's draws.
void NoteShaderCompileActivity(bool busy);
// Any thread.
bool IsShaderCompileIndicatorShown();
// Called (from the frame producer's thread) when the indicator starts to show. Empty to remove;
// no call is running once this returns.
void SetShaderCompileIndicatorListener(std::function<void()> on_shown);

}  // namespace rex::ui
