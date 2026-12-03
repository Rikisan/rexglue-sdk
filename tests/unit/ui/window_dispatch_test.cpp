/**
 * @file        ui/window_dispatch_test.cpp
 * @brief       Tests for the UI loop's bounded dispatch of pending functions
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              Derived from 2023PerfectDark/Perfect-Dark-Zero-Reinstated v143
 *              (tests/unit/ui/window_dispatch_test.cpp), MIT License.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "ui/test_windowed_app.h"

using rex::ui::test::TestAppContext;

namespace {
constexpr size_t kCap = TestAppContext::kMaxPendingFunctionsPerDispatch;
}  // namespace

TEST_CASE("A wakeup runs one turn of a function that requeues itself", "[ui][dispatch]") {
  TestAppContext context;
  size_t calls = 0;
  std::function<void()> repeat;
  repeat = [&] {
    if (++calls < 200) {
      CHECK(context.CallInUIThreadDeferred(repeat));
    }
  };
  REQUIRE(context.CallInUIThreadDeferred(repeat));
  for (size_t turn = 1; turn <= 200; ++turn) {
    context.DispatchPendingFunctionsFromUIThread();
    CHECK(calls == turn);
  }
  // One wakeup per post: requeueing does not add wakeups of its own.
  CHECK(context.notifications == 200);
}

TEST_CASE("A wakeup runs a backlog in capped batches, in order", "[ui][dispatch]") {
  TestAppContext context;
  std::vector<size_t> executed;
  for (size_t i = 0; i < 4 * kCap + 1; ++i) {
    REQUIRE(context.CallInUIThreadDeferred([&, i] { executed.push_back(i); }));
  }
  REQUIRE(context.notifications == 4 * kCap + 1);
  for (size_t expected : {kCap, 2 * kCap, 3 * kCap, 4 * kCap, 4 * kCap + 1}) {
    context.DispatchPendingFunctionsFromUIThread();
    CHECK(executed.size() == expected);
  }
  for (size_t i = 0; i < executed.size(); ++i) {
    CHECK(executed[i] == i);
  }
  // Each capped batch that left earlier functions asked for one more wakeup.
  CHECK(context.notifications == 4 * kCap + 1 + 4);
  context.DispatchPendingFunctionsFromUIThread();
  CHECK(executed.size() == 4 * kCap + 1);
  CHECK(context.notifications == 4 * kCap + 1 + 4);
}

TEST_CASE("Functions queued during a wakeup wait for the next one", "[ui][dispatch]") {
  TestAppContext context;
  std::vector<int> executed;
  for (int i = 0; i < 5; ++i) {
    REQUIRE(context.CallInUIThreadDeferred([&, i] {
      executed.push_back(i);
      CHECK(context.CallInUIThreadDeferred([&, i] { executed.push_back(i + 5); }));
    }));
  }
  context.DispatchPendingFunctionsFromUIThread();
  CHECK(executed == std::vector<int>{0, 1, 2, 3, 4});
  context.DispatchPendingFunctionsFromUIThread();
  CHECK(executed == std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9});
}

TEST_CASE("An empty wakeup does nothing", "[ui][dispatch]") {
  TestAppContext context;
  context.DispatchPendingFunctionsFromUIThread();
  CHECK(context.notifications == 0);
}

TEST_CASE("Explicit drains and the quit still run everything", "[ui][dispatch]") {
  TestAppContext context;
  size_t calls = 0;
  std::function<void()> repeat;
  repeat = [&] {
    if (++calls < 300) {
      CHECK(context.CallInUIThreadDeferred(repeat));
    }
  };
  REQUIRE(context.CallInUIThreadDeferred(repeat));
  SECTION("explicit drain") {
    context.ExecutePendingFunctionsFromUIThread();
    CHECK(calls == 300);
    CHECK(context.CallInUIThreadDeferred([] {}));
  }
  SECTION("quit") {
    context.QuitFromUIThread();
    CHECK(calls == 300);
    CHECK(context.HasQuitFromUIThread());
    CHECK(context.quits == 1);
    CHECK_FALSE(context.CallInUIThreadDeferred([] {}));
    context.QuitFromUIThread();
    CHECK(context.quits == 1);
  }
}

TEST_CASE("Destroying the context runs functions queued during its final drain",
          "[ui][dispatch]") {
  size_t calls = 0;
  auto context = std::make_unique<TestAppContext>();
  rex::ui::WindowedAppContext* base = context.get();
  std::function<void()> repeat;
  repeat = [&] {
    if (++calls < 300) {
      CHECK(base->CallInUIThreadDeferred(repeat));
    }
  };
  REQUIRE(context->CallInUIThreadDeferred(repeat));
  context.reset();
  CHECK(calls == 300);
}

TEST_CASE("Synchronous calls behind a backlog complete on the UI thread", "[ui][dispatch]") {
  TestAppContext context;
  std::vector<int> order;
  REQUIRE(context.CallInUIThreadDeferred([&] { order.push_back(2); }));
  // On the UI thread: inline.
  REQUIRE(context.CallInUIThreadSynchronous([&] { order.push_back(1); }));
  CHECK(order == std::vector<int>{1});
  context.ExecutePendingFunctionsFromUIThread();
  CHECK(order == std::vector<int>{1, 2});

  const auto ui_thread = std::this_thread::get_id();
  const size_t backlog = 2 * kCap + 2;
  for (size_t i = 0; i < backlog; ++i) {
    REQUIRE(context.CallInUIThreadDeferred([] {}));
  }
  std::atomic<bool> completed{false};
  bool accepted = false;
  std::thread::id execution_thread;
  std::thread worker([&] {
    accepted = context.CallInUIThreadSynchronous(
        [&] { execution_thread = std::this_thread::get_id(); });
    completed = true;
  });
  CHECK(context.WaitForNotifications(1 + backlog + 1));
  context.DispatchPendingFunctionsFromUIThread();
  CHECK_FALSE(completed.load());
  context.DispatchPendingFunctionsFromUIThread();
  CHECK_FALSE(completed.load());
  // The full drain is also the cleanup if a check above failed.
  context.ExecutePendingFunctionsFromUIThread();
  worker.join();
  CHECK(accepted);
  CHECK(completed.load());
  CHECK(execution_thread == ui_thread);
}
