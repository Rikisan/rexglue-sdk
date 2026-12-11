/**
 * @file        notify_listener_test.cpp
 * @brief       Notification listener system, area and version filtering
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */

#include <chrono>
#include <catch2/catch_test_macros.hpp>

#include <rex/system/xnotifylistener.h>

namespace {
class Listener : public rex::system::XNotifyListener {
 public:
  Listener() : XNotifyListener(nullptr) {}
  bool Signaled() {
    return rex::thread::Wait(GetWaitHandle(), false, std::chrono::milliseconds(0)) ==
           rex::thread::WaitResult::kSuccess;
  }
};
constexpr uint32_t kOrdinary = (3u << 25) | (1u << 16) | 42u;
constexpr uint32_t kSystem = kOrdinary | 0x80000000u;
}  // namespace

TEST_CASE("Ordinary listeners ignore system-only events without signalling",
          "[kernel][notify_listener]") {
  Listener listener;
  listener.Initialize(1ull << 3, 2);
  CHECK_FALSE(listener.is_system());
  listener.EnqueueNotification(kSystem, 99);
  CHECK_FALSE(listener.Signaled());
  uint32_t id = 0, data = 0;
  CHECK_FALSE(listener.DequeueNotification(&id, &data));
  listener.EnqueueNotification(kOrdinary, 17);
  listener.EnqueueNotification(kSystem, 99);
  CHECK(listener.Signaled());
  REQUIRE(listener.DequeueNotification(&id, &data));
  CHECK(id == kOrdinary);
  CHECK(data == 17);
  CHECK_FALSE(listener.Signaled());
}

TEST_CASE("System listeners receive both event kinds and retain area/version filtering",
          "[kernel][notify_listener]") {
  Listener listener;
  listener.Initialize(1ull << 3, 2, true);
  CHECK(listener.is_system());
  CHECK(listener.max_version() == 2);
  uint32_t id = 0, data = 0;
  for (const uint32_t notification : {kOrdinary, kSystem}) {
    listener.EnqueueNotification(notification, 7);
    CHECK(listener.Signaled());
    REQUIRE(listener.DequeueNotification(&id, &data));
    CHECK(id == notification);
    CHECK(data == 7);
  }
  listener.EnqueueNotification(kSystem + (2u << 16), 1);  // Version 3 > maximum 2.
  listener.EnqueueNotification(kSystem ^ (1u << 25), 2);  // Area 2 is not selected.
  CHECK_FALSE(listener.Signaled());
  CHECK_FALSE(listener.DequeueNotification(&id, &data));
}
