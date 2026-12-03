/**
 * @file        ui/test_windowed_app.h
 * @brief       A UI loop context and a window without a platform, for tests
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              Derived from 2023PerfectDark/Perfect-Dark-Zero-Reinstated v143
 *              (tests/unit/ui/window_dispatch_test.cpp), MIT License.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>

#include <rex/ui/window.h>
#include <rex/ui/windowed_app_context.h>

namespace rex::ui::test {

// Only the platform's wakeup and quit are replaced: queueing and running the
// pending functions are WindowedAppContext's own. The thread constructing it
// is its UI thread.
class TestAppContext final : public WindowedAppContext {
 public:
  // One wakeup of the platform loop.
  using WindowedAppContext::DispatchPendingFunctionsFromUIThread;
  using WindowedAppContext::kMaxPendingFunctionsPerDispatch;

  // Wakeups requested (NotifyUILoopOfPendingFunctions), one per post.
  std::atomic<size_t> notifications{0};
  size_t quits = 0;

  bool WaitForNotifications(size_t count) {
    std::unique_lock lock(notification_mutex_);
    return notification_cv_.wait_for(lock, std::chrono::seconds(5),
                                     [&] { return notifications.load() >= count; });
  }

 protected:
  void NotifyUILoopOfPendingFunctions() override {
    {
      std::lock_guard lock(notification_mutex_);
      ++notifications;
    }
    notification_cv_.notify_all();
  }
  void PlatformQuitFromUIThread() override { ++quits; }

 private:
  std::mutex notification_mutex_;
  std::condition_variable notification_cv_;
};

// A window that is never opened: it records the relative mouse mode changes
// (the capture's platform side).
class TestWindow final : public Window {
 public:
  explicit TestWindow(WindowedAppContext& context) : Window(context, "test", 640, 480) {}
  ~TestWindow() override { EnterDestructor(); }

  std::vector<bool> relative_changes;

  bool SetRelativeMouseMode(bool enable) override {
    relative_changes.push_back(enable);
    return true;
  }

 protected:
  bool OpenImpl() override { return true; }
  void RequestCloseImpl() override {}
  std::unique_ptr<Surface> CreateSurfaceImpl(Surface::TypeFlags) override { return nullptr; }
  void RequestPaintImpl() override {}
};

}  // namespace rex::ui::test
