/**
 * @file        graphics/draw_resolution_scale_request_test.cpp
 * @brief       Tests for merging pending draw resolution scale requests
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/draw_resolution_scale_request.h>

using namespace rex::graphics;

namespace {
constexpr uint32_t ScaleX(uint32_t request) { return request & 0xFF; }
constexpr uint32_t ScaleY(uint32_t request) { return (request >> 8) & 0xFF; }
constexpr bool Forced(uint32_t request) {
  return (request & kDrawResolutionScaleRequestForceRebuild) != 0;
}
}  // namespace

TEST_CASE("A request packs its scale and is never zero", "[graphics][resolution_scale]") {
  constexpr uint32_t request = PackDrawResolutionScaleRequest(3, 2, false);
  static_assert(ScaleX(request) == 3 && ScaleY(request) == 2 && !Forced(request));
  static_assert(PackDrawResolutionScaleRequest(1, 1, false) != 0);
  CHECK(Forced(PackDrawResolutionScaleRequest(1, 1, true)));
  CHECK((PackDrawResolutionScaleRequest(1, 1, false) & kDrawResolutionScaleRequestValid) != 0);
}

TEST_CASE("A plain request does not drop a pending forced rebuild", "[graphics][resolution_scale]") {
  const uint32_t forced = PackDrawResolutionScaleRequest(2, 2, true);
  const uint32_t merged = MergeDrawResolutionScaleRequest(forced, 3, 3, false);
  CHECK(ScaleX(merged) == 3);
  CHECK(ScaleY(merged) == 3);
  CHECK(Forced(merged));
}

TEST_CASE("Without a pending rebuild a plain request stays plain", "[graphics][resolution_scale]") {
  CHECK_FALSE(Forced(MergeDrawResolutionScaleRequest(0, 2, 2, false)));
  CHECK_FALSE(Forced(MergeDrawResolutionScaleRequest(PackDrawResolutionScaleRequest(1, 1, false),
                                                     2, 2, false)));
  CHECK(Forced(MergeDrawResolutionScaleRequest(0, 2, 2, true)));
}

TEST_CASE("Storing merges with the pending request; a taken request is gone",
          "[graphics][resolution_scale]") {
  std::atomic<uint32_t> pending{0};
  StoreDrawResolutionScaleRequest(pending, 2, 2, true);
  StoreDrawResolutionScaleRequest(pending, 3, 1, false);
  CHECK(ScaleX(pending) == 3);
  CHECK(ScaleY(pending) == 1);
  CHECK(Forced(pending));
  // Taken by the command processor (TakeDrawResolutionScaleRequest).
  pending.store(0);
  StoreDrawResolutionScaleRequest(pending, 1, 1, false);
  CHECK_FALSE(Forced(pending));
}

TEST_CASE("Concurrent plain requests never drop a forced one", "[graphics][resolution_scale]") {
  for (int round = 0; round < 200; ++round) {
    std::atomic<uint32_t> pending{0};
    std::vector<std::thread> threads;
    for (uint32_t t = 0; t < 4; ++t) {
      threads.emplace_back([&pending, t] {
        for (int i = 0; i < 100; ++i) {
          StoreDrawResolutionScaleRequest(pending, 1 + t, 1 + t, false);
        }
      });
    }
    StoreDrawResolutionScaleRequest(pending, 2, 2, true);
    for (std::thread& thread : threads) {
      thread.join();
    }
    CHECK(Forced(pending));
    CHECK(ScaleX(pending) >= 1);
    CHECK(ScaleX(pending) <= 4);
  }
}
