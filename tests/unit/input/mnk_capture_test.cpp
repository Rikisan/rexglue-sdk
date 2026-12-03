/**
 * @file        input/mnk_capture_test.cpp
 * @brief       Tests for the MnK driver's mouse capture requests to the UI thread
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              Derived from 2023PerfectDark/Perfect-Dark-Zero-Reinstated v143
 *              (tests/unit/ui/window_dispatch_test.cpp), MIT License.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <atomic>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/cvar.h>
#include <rex/input/mnk/mnk_input_driver.h>
#include <rex/system/xtypes.h>
#include <rex/ui/ui_event.h>

#include "ui/test_windowed_app.h"

using rex::ui::test::TestAppContext;
using rex::ui::test::TestWindow;
using rex::X_RESULT;  // X_ERROR_* expand to it unqualified.

namespace {

// The real MnkInputDriver, WindowedAppContext and Window; only the platform
// wakeup and the relative mouse mode are fakes.
class CaptureFixture {
 public:
  TestAppContext context;
  TestWindow window{context};
  rex::input::mnk::MnkInputDriver driver{nullptr, 0};
  rex::input::DeviceId id{};

  CaptureFixture() {
    for (const auto& [name, value] : std::vector<std::pair<const char*, const char*>>{
             {"mnk_mode", "true"}, {"mnk_passthrough", "false"}, {"mnk_mouse", "true"}}) {
      previous_.emplace_back(name, rex::cvar::GetFlagByName(name));
      REQUIRE(rex::cvar::SetFlagByName(name, value));
    }
    previous_look_ = rex::input::mnk::IsMouseLookActive();
    rex::input::mnk::SetMouseLookActive(true);
    REQUIRE(driver.Setup() == 0);
    std::vector<rex::input::DeviceInfo> devices;
    driver.EnumerateDevices(devices);
    REQUIRE(devices.size() == 1);
    id = devices.front().id;
  }
  ~CaptureFixture() {
    for (auto it = previous_.rbegin(); it != previous_.rend(); ++it) {
      rex::cvar::SetFlagByName(it->first, it->second);
    }
    rex::input::mnk::SetMouseLookActive(previous_look_);
  }

  void Attach() { driver.OnWindowAvailable(&window); }
  void Poll(size_t count = 1) {
    for (size_t i = 0; i < count; ++i) {
      rex::input::X_INPUT_STATE state{};
      REQUIRE(driver.GetDeviceState(id, &state) == X_ERROR_SUCCESS);
    }
  }
  void Look(bool active) { rex::input::mnk::SetMouseLookActive(active); }
  // One turn of the UI loop.
  void Turn() { context.ExecutePendingFunctionsFromUIThread(); }

 private:
  std::vector<std::pair<std::string, std::string>> previous_;
  bool previous_look_ = false;
};

}  // namespace

TEST_CASE("A steady capture request does not post for every poll", "[input][mnk][capture]") {
  CaptureFixture f;
  f.Attach();
  f.Look(false);
  f.Poll(1000);
  CHECK(f.context.notifications == 0);
  f.Look(true);
  f.Poll(1000);
  CHECK(f.context.notifications == 1);
  f.Turn();
  REQUIRE(f.window.relative_changes == std::vector<bool>{true});
  CHECK(f.window.IsMouseCaptureRequested());
  for (int turn = 0; turn < 10; ++turn) {
    f.Poll(1000);
    f.Turn();
  }
  CHECK(f.context.notifications == 1);
  CHECK(f.window.relative_changes.size() == 1);
  f.Look(false);
  f.Poll(1000);
  CHECK(f.context.notifications == 2);
  f.Turn();
  CHECK(f.window.relative_changes == std::vector<bool>{true, false});
  CHECK_FALSE(f.window.IsMouseCaptureRequested());
  f.Poll(1000);
  CHECK(f.context.notifications == 2);
}

TEST_CASE("Capture changes before the UI turn coalesce to the newest", "[input][mnk][capture]") {
  CaptureFixture f;
  f.Attach();
  f.Poll();
  f.Look(false);
  f.Poll();
  // The second change found the first post still pending.
  CHECK(f.context.notifications == 1);
  f.Turn();
  CHECK(f.window.relative_changes.empty());
  f.Look(true);
  f.Poll();
  f.Turn();
  CHECK(f.context.notifications == 2);
  CHECK(f.window.relative_changes == std::vector<bool>{true});
}

TEST_CASE("Polls without a window and reattaching still capture", "[input][mnk][capture]") {
  CaptureFixture f;
  f.Poll(1000);
  CHECK(f.context.notifications == 0);
  f.Attach();
  f.Poll();
  f.Turn();
  CHECK(f.window.relative_changes == std::vector<bool>{true});
  rex::ui::UIEvent closing(&f.window);
  f.driver.OnClosing(closing);
  CHECK(f.window.relative_changes == std::vector<bool>{true, false});
  f.Poll(1000);
  CHECK(f.context.notifications == 1);
  // The same request again, on a window attached anew.
  f.Attach();
  f.Poll();
  f.Turn();
  CHECK(f.context.notifications == 2);
  CHECK(f.window.relative_changes == std::vector<bool>{true, false, true});
}

TEST_CASE("A focus loss withdraws a queued capture; regaining it asks anew",
          "[input][mnk][capture]") {
  CaptureFixture f;
  f.Attach();
  f.Poll();
  rex::ui::UISetupEvent event(&f.window);
  f.driver.OnLostFocus(event);
  f.Turn();
  f.Poll(1000);
  CHECK(f.context.notifications == 1);
  CHECK(f.window.relative_changes.empty());
  f.driver.OnGotFocus(event);
  f.Poll();
  f.Turn();
  CHECK(f.context.notifications == 2);
  CHECK(f.window.relative_changes == std::vector<bool>{true});
  f.driver.OnLostFocus(event);
  CHECK(f.window.relative_changes == std::vector<bool>{true, false});
}

TEST_CASE("Detaching runs a queued capture update behind other UI work",
          "[input][mnk][capture]") {
  CaptureFixture f;
  f.Attach();
  size_t background_calls = 0;
  for (int i = 0; i < 150; ++i) {
    REQUIRE(f.context.CallInUIThreadDeferred([&] { ++background_calls; }));
  }
  f.Poll();
  rex::ui::UIEvent closing(&f.window);
  f.driver.OnClosing(closing);
  // Canceled at detach: the queued update reaches no driver state.
  f.Turn();
  CHECK(background_calls == 150);
  CHECK(f.window.relative_changes.empty());
}

TEST_CASE("Refused posts after a quit leave a later window working", "[input][mnk][capture]") {
  CaptureFixture f;
  f.Attach();
  f.context.QuitFromUIThread();
  f.Poll(10);
  CHECK(f.context.notifications == 0);
  rex::ui::UIEvent closing(&f.window);
  f.driver.OnClosing(closing);

  TestAppContext next_context;
  TestWindow next_window(next_context);
  f.driver.OnWindowAvailable(&next_window);
  f.Poll();
  next_context.ExecutePendingFunctionsFromUIThread();
  CHECK(next_context.notifications == 1);
  CHECK(next_window.relative_changes == std::vector<bool>{true});
  rex::ui::UIEvent next_closing(&next_window);
  f.driver.OnClosing(next_closing);
}

TEST_CASE("A guest thread polling during focus changes never captures without focus",
          "[input][mnk][capture]") {
  CaptureFixture f;
  f.Attach();
  rex::ui::UISetupEvent event(&f.window);
  std::atomic<bool> stop{false};
  std::thread guest([&] {
    while (!stop.load(std::memory_order_relaxed)) {
      rex::input::X_INPUT_STATE state{};
      f.driver.GetDeviceState(f.id, &state);
    }
  });
  for (int round = 0; round < 200; ++round) {
    f.driver.OnLostFocus(event);
    f.Turn();
    // Whatever the guest posted around the loss: released, and stays so.
    CHECK_FALSE(f.window.IsMouseCaptureRequested());
    f.driver.OnGotFocus(event);
    f.Turn();
  }
  stop = true;
  guest.join();
  f.Turn();
  // Only changes are posted: at most two a round, not one a poll.
  CHECK(f.context.notifications <= 2 * 200 + 2);
}
