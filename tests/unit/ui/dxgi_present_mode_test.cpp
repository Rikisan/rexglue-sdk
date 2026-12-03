/**
 * @file        ui/dxgi_present_mode_test.cpp
 * @brief       Tests for the DXGI presenters' Present arguments
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/ui/dxgi_present_mode.h>

using rex::ui::GetDxgiPresentMode;

// Usable where the presenters need it, at compile time too.
static_assert(GetDxgiPresentMode(true, true).sync_interval == 1);
static_assert(!GetDxgiPresentMode(true, true).restart);

TEST_CASE("present_vsync keeps the queued frames, on the refresh, without tearing",
          "[ui][presenter]") {
  for (bool allows_tearing : {false, true}) {
    const auto mode = GetDxgiPresentMode(true, allows_tearing);
    CHECK(mode.sync_interval == 1);
    // DXGI_PRESENT_RESTART would drop frames already waiting for a refresh.
    CHECK_FALSE(mode.restart);
    CHECK_FALSE(mode.allow_tearing);
  }
}

TEST_CASE("Without present_vsync frames go at once, the newest replacing queued ones",
          "[ui][presenter]") {
  const auto tearing = GetDxgiPresentMode(false, true);
  CHECK(tearing.sync_interval == 0);
  CHECK(tearing.restart);
  CHECK(tearing.allow_tearing);
  // Tearing only where the swap chain was made for it.
  const auto no_tearing = GetDxgiPresentMode(false, false);
  CHECK(no_tearing.sync_interval == 0);
  CHECK(no_tearing.restart);
  CHECK_FALSE(no_tearing.allow_tearing);
}
