/**
 * @file        ui/deferred_call_test.cpp
 * @brief       Tests for coalescing and late UI posts during owner teardown
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#include <catch2/catch_test_macros.hpp>

#include <deque>
#include <atomic>
#include <functional>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <rex/ui/deferred_call.h>

namespace {
struct UIQueue {
  std::deque<std::function<void()>> calls;
  bool operator()(std::function<void()> call) {
    calls.push_back(std::move(call));
    return true;
  }
  void Run() {
    while (!calls.empty()) {
      auto call = std::move(calls.front());
      calls.pop_front();
      call();
    }
  }
};
}  // namespace

TEST_CASE("Deferred UI calls coalesce and use the latest owner state", "[ui][pdzr]") {
  UIQueue ui;
  int requested = 0, applied = -1, count = 0;
  rex::ui::DeferredCall call([&] {
    applied = requested;
    ++count;
  });
  for (int i = 0; i < 100; ++i) {
    requested = i;
    REQUIRE(call.Queue(ui));
  }
  REQUIRE(ui.calls.size() == 1);
  ui.Run();
  CHECK(applied == 99);
  CHECK(count == 1);
  REQUIRE(call.Queue(ui));
  ui.Run();
  CHECK(count == 2);
}

TEST_CASE("A copied UI call posted after owner destruction is canceled", "[ui][pdzr]") {
  UIQueue ui;
  auto owner = std::make_unique<int>(0);
  std::optional<rex::ui::DeferredCall> attached;
  attached.emplace([ptr = owner.get()] { ++*ptr; });
  auto producer_copy = *attached;
  std::mutex state_mutex;
  {
    std::lock_guard lock(state_mutex);
    attached->CancelFromUIThread();
    attached.reset();
    owner.reset();
  }
  // Models the producer resuming its post after detach has finished. The
  // poster can acquire the owner's state lock, as an SDL callback may do.
  REQUIRE(producer_copy.Queue([&](std::function<void()> fn) {
    std::lock_guard lock(state_mutex);
    return ui(std::move(fn));
  }));
  ui.Run();  // Must not dereference the deleted owner.
}

TEST_CASE("Canceling old UI work does not cancel a new attachment", "[ui][pdzr]") {
  UIQueue ui;
  int old_calls = 0, new_calls = 0;
  rex::ui::DeferredCall old([&] { ++old_calls; });
  REQUIRE(old.Queue(ui));
  old.CancelFromUIThread();
  rex::ui::DeferredCall current([&] { ++new_calls; });
  REQUIRE(current.Queue(ui));
  ui.Run();
  CHECK(old_calls == 0);
  CHECK(new_calls == 1);
}

TEST_CASE("Rejected UI posts can be retried", "[ui][pdzr]") {
  UIQueue ui;
  int count = 0;
  rex::ui::DeferredCall call([&] { ++count; });
  CHECK_FALSE(call.Queue([](std::function<void()>) { return false; }));
  REQUIRE(call.Queue(ui));
  ui.Run();
  CHECK(count == 1);
}

TEST_CASE("A UI callback can enqueue or cancel itself", "[ui][pdzr]") {
  UIQueue ui;
  int count = 0;
  std::optional<rex::ui::DeferredCall> call;
  call.emplace([&] {
    if (++count == 1) {
      REQUIRE(call->Queue(ui));
    } else {
      call->CancelFromUIThread();
    }
  });
  REQUIRE(call->Queue(ui));
  ui.Run();
  CHECK(count == 2);
  REQUIRE(call->Queue(ui));
  ui.Run();
  CHECK(count == 2);
}

TEST_CASE("Concurrent producers coalesce without holding the owner's state lock", "[ui][pdzr]") {
  UIQueue ui;
  std::mutex state_mutex, post_mutex;
  std::latch start(1);
  std::atomic<int> requested{0};
  int applied = 0, calls = 0;
  rex::ui::DeferredCall attached([&] {
    applied = requested.load();
    ++calls;
  });
  std::vector<std::thread> producers;
  for (int i = 0; i < 4; ++i) {
    producers.emplace_back([&] {
      start.wait();
      for (int n = 0; n < 100; ++n) {
        auto copy = [&] {
          std::lock_guard lock(state_mutex);
          return attached;
        }();
        ++requested;
        copy.Queue([&](std::function<void()> fn) {
          std::lock_guard state_lock(state_mutex);  // Models reentrant SDL locking.
          std::lock_guard post_lock(post_mutex);
          return ui(std::move(fn));
        });
      }
    });
  }
  start.count_down();
  for (auto& producer : producers)
    producer.join();
  REQUIRE(ui.calls.size() == 1);
  ui.Run();
  CHECK(calls == 1);
  CHECK(applied == 400);
}

TEST_CASE("An in-flight UI post can finish after cancel and destruction", "[ui][pdzr]") {
  UIQueue ui;
  std::latch posting(1), detached(1);
  auto owner = std::make_unique<int>(0);
  rex::ui::DeferredCall attached([ptr = owner.get()] { ++*ptr; });
  std::thread producer([copy = attached, &ui, &posting, &detached] {
    copy.Queue([&](std::function<void()> fn) {
      posting.count_down();
      detached.wait();
      return ui(std::move(fn));
    });
  });
  posting.wait();
  attached.CancelFromUIThread();
  owner.reset();
  detached.count_down();
  producer.join();
  ui.Run();  // No callback to the destroyed owner, even with the post in flight.
}
