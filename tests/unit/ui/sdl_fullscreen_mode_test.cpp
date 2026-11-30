/**
 * @file        ui/sdl_fullscreen_mode_test.cpp
 * @brief       Fullscreen requests must preserve monitor and exact mode identity
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#include <catch2/catch_test_macros.hpp>

#include <limits>

#include <rex/ui/sdl_fullscreen_mode.h>

using rex::ui::detail::FullscreenModeUnchanged;

TEST_CASE("Equal exclusive and borderless fullscreen requests can be skipped", "[ui][pdzr]") {
  const SDL_DisplayMode mode{1,      SDL_PIXELFORMAT_XRGB8888, 1920, 1080, 1.0f, 120.0f, 120, 1,
                             nullptr};
  CHECK(FullscreenModeUnchanged(true, true, &mode, &mode));
  CHECK(FullscreenModeUnchanged(true, true, nullptr, nullptr));
  CHECK_FALSE(FullscreenModeUnchanged(true, true, nullptr, &mode));
  CHECK_FALSE(FullscreenModeUnchanged(true, true, &mode, nullptr));
  // Entering/leaving fullscreen must still run even when the mode matches.
  for (bool active : {false, true}) {
    for (bool requested : {false, true}) {
      if (active && requested)
        continue;
      CHECK_FALSE(FullscreenModeUnchanged(active, requested, &mode, &mode));
      CHECK_FALSE(FullscreenModeUnchanged(active, requested, nullptr, nullptr));
    }
  }
}

TEST_CASE("Fullscreen equality includes display format density and exact refresh", "[ui][pdzr]") {
  const SDL_DisplayMode mode{1,      SDL_PIXELFORMAT_XRGB8888, 1920, 1080, 1.0f, 120.0f, 120, 1,
                             nullptr};
  auto changed = mode;
  SECTION("Another monitor with identical dimensions") {
    changed.displayID = 2;
  }
  SECTION("Another format") {
    changed.format = SDL_PIXELFORMAT_XBGR8888;
  }
  SECTION("Width") {
    ++changed.w;
  }
  SECTION("Height") {
    ++changed.h;
  }
  SECTION("Pixel density") {
    changed.pixel_density = 2.0f;
  }
  SECTION("Refresh rate") {
    changed.refresh_rate = 119.88f;
  }
  SECTION("Refresh numerator despite the same rounded float") {
    ++changed.refresh_rate_numerator;
  }
  SECTION("Refresh denominator despite the same rounded float") {
    ++changed.refresh_rate_denominator;
  }
  SECTION("Different backend mode identity") {
    changed.internal = reinterpret_cast<SDL_DisplayModeData*>(uintptr_t(1));
  }
  SECTION("Invalid refresh is never considered equal") {
    changed.refresh_rate = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(FullscreenModeUnchanged(true, true, &changed, &changed));
  }
  CHECK_FALSE(FullscreenModeUnchanged(true, true, &mode, &changed));
}
