/**
 * @file        ui/guest_output_liveness_test.cpp
 * @brief       Tests of the window in which guest frames count as still arriving
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <chrono>

#include <rex/ui/guest_output_liveness.h>

using rex::ui::IsGuestOutputLive;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

TEST_CASE("Guest frames count as arriving for 100 ms after the last one", "[ui]") {
  const Clock::time_point last = Clock::time_point(10s);
  CHECK(IsGuestOutputLive(last, last));
  CHECK(IsGuestOutputLive(last + 99ms, last));
  CHECK_FALSE(IsGuestOutputLive(last + 100ms, last));
  CHECK_FALSE(IsGuestOutputLive(last + 5s, last));
}

TEST_CASE("No guest frame yet, or a clock behind it, is not live", "[ui]") {
  CHECK_FALSE(IsGuestOutputLive(Clock::time_point(10s), Clock::time_point{}));
  CHECK_FALSE(IsGuestOutputLive(Clock::time_point(10s) - 1ms, Clock::time_point(10s)));
}
