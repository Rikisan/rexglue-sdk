/**
 * @file        ui/shader_compile_activity.cpp
 * @brief       Shader compilation activity reported by the GPU backends
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/ui/shader_compile_activity.h>

#include <atomic>
#include <mutex>

namespace rex::ui {

namespace {
std::mutex activity_mutex;
ShaderCompileFilter activity_filter;
std::function<void()> activity_listener;
std::atomic<bool> activity_shown{false};
}  // namespace

void NoteShaderCompileActivity(bool busy) {
  std::lock_guard<std::mutex> lock(activity_mutex);
  const bool shown = activity_filter.Update(ShaderCompileFilter::Clock::now(), busy);
  if (shown == activity_shown.load(std::memory_order_relaxed)) {
    return;
  }
  activity_shown.store(shown, std::memory_order_relaxed);
  if (shown && activity_listener) {
    activity_listener();
  }
}

bool IsShaderCompileIndicatorShown() {
  return activity_shown.load(std::memory_order_relaxed);
}

void SetShaderCompileIndicatorListener(std::function<void()> on_shown) {
  std::lock_guard<std::mutex> lock(activity_mutex);
  activity_listener = std::move(on_shown);
}

}  // namespace rex::ui
