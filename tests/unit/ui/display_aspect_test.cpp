/**
 * @file        ui/display_aspect_test.cpp
 * @brief       Tests of display_aspect: ratio parsing, the resolved request, helpers
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>

#include <rex/cvar.h>
#include <rex/ui/display_aspect.h>

namespace da = rex::ui::display_aspect;
using da::Ratio;

TEST_CASE("display_aspect ParseRatio", "[display_aspect]") {
  Ratio r;
  REQUIRE(da::ParseRatio("16:9", r));
  CHECK(r == Ratio{16, 9});
  REQUIRE(da::ParseRatio("21:9", r));
  CHECK(r == Ratio{7, 3});
  REQUIRE(da::ParseRatio("3440x1440", r));
  CHECK(r == Ratio{43, 18});
  REQUIRE(da::ParseRatio(" 2560 X 1080 ", r));
  CHECK(r == Ratio{64, 27});
  REQUIRE(da::ParseRatio("64/27", r));
  CHECK(r == Ratio{64, 27});
  REQUIRE(da::ParseRatio("2.39", r));
  CHECK(r == Ratio{239, 100});
  REQUIRE(da::ParseRatio("4", r));
  CHECK(r == Ratio{4, 1});

  r = {5, 5};
  for (const char* bad : {"", "auto", "original", "0:9", "16:0", "16:", ":9", "abc", "100:1",
                          "1:100", "-16:9", "16:9:1", "0.1", "nan", "1e9"}) {
    INFO(bad);
    CHECK_FALSE(da::ParseRatio(bad, r));
  }
  CHECK(r == Ratio{5, 5});  // unchanged on failure
}

TEST_CASE("display_aspect MakeRatio and RatioFromValue", "[display_aspect]") {
  CHECK(da::MakeRatio(1920, 1080) == Ratio{16, 9});
  CHECK(da::MakeRatio(5120, 1440) == Ratio{32, 9});
  CHECK_FALSE(da::MakeRatio(0, 1080).valid());
  CHECK_FALSE(da::MakeRatio(1920, 0).valid());
  // Coprime terms above kMaxTerm are approximated.
  const Ratio big = da::MakeRatio(4000037, 3000017);
  REQUIRE(big.valid());
  CHECK(big.x <= da::kMaxTerm);
  CHECK(big.y <= da::kMaxTerm);
  CHECK(big.value() == Catch::Approx(4000037.0 / 3000017.0).epsilon(1e-4));

  CHECK(da::RatioFromValue(16.0 / 9.0).value() == Catch::Approx(16.0 / 9.0).epsilon(1e-4));
  CHECK(da::RatioFromValue(2.5) == Ratio{5, 2});
  CHECK_FALSE(da::RatioFromValue(0.0).valid());
  CHECK_FALSE(da::RatioFromValue(-1.0).valid());
  CHECK_FALSE(da::RatioFromValue(std::nan("")).valid());
}

TEST_CASE("display_aspect Clamp", "[display_aspect]") {
  CHECK(da::Clamp({43, 18}, {16, 9}, {32, 9}) == Ratio{43, 18});
  CHECK(da::Clamp({32, 9}, {16, 9}, {64, 27}) == Ratio{64, 27});
  CHECK(da::Clamp({4, 3}, {16, 9}, {}) == Ratio{16, 9});
  CHECK(da::Clamp({4, 3}, {}, {}) == Ratio{4, 3});
  CHECK_FALSE(da::Clamp({}, {16, 9}, {32, 9}).valid());
}

TEST_CASE("display_aspect CenteredRegion", "[display_aspect]") {
  const da::Region wide = da::CenteredRegion(3440.0f, 1440.0f, {16, 9});
  CHECK(wide.width == Catch::Approx(2560.0f));
  CHECK(wide.x == Catch::Approx(440.0f));
  CHECK(wide.y == 0.0f);
  CHECK(wide.height == 1440.0f);

  const da::Region same = da::CenteredRegion(1920.0f, 1080.0f, {16, 9});
  CHECK(same.x == 0.0f);
  CHECK(same.width == 1920.0f);

  const da::Region narrow = da::CenteredRegion(1280.0f, 1024.0f, {16, 9});
  CHECK(narrow.x == 0.0f);
  CHECK(narrow.width == 1280.0f);

  const da::Region unlimited = da::CenteredRegion(5120.0f, 1440.0f, {});
  CHECK(unlimited.x == 0.0f);
  CHECK(unlimited.width == 5120.0f);
}

TEST_CASE("display_aspect Hor+ helpers", "[display_aspect]") {
  // 16:9 to 21:9 (64:27): the horizontal scale shrinks by 3/4.
  CHECK(da::HorPlusScaleX(1.0f, 16.0 / 9.0, 64.0 / 27.0) == Catch::Approx(0.75f));
  // 90 degrees across 16:9 at 32:9: tan of the half-angle doubles.
  const float fov = da::HorPlusFovX(1.5707963267948966f, 16.0 / 9.0, 32.0 / 9.0);
  CHECK(fov == Catch::Approx(2.0 * std::atan(2.0)).epsilon(1e-5));
  // Invalid aspects leave the value alone.
  CHECK(da::HorPlusScaleX(1.25f, 0.0, 2.0) == 1.25f);
  CHECK(da::HorPlusFovX(1.25f, 1.0, -1.0) == 1.25f);
}

TEST_CASE("display_aspect request follows the setting and the output", "[display_aspect]") {
  REQUIRE(rex::cvar::SetFlagByName("resolution", ""));
  REQUIRE(rex::cvar::SetFlagByName("display_aspect", "original"));
  da::Request request = da::GetRequest();
  CHECK(request.mode == da::Mode::kOriginal);
  CHECK_FALSE(request.ratio.valid());
  CHECK(request.generation != 0);

  REQUIRE(rex::cvar::SetFlagByName("display_aspect", "auto"));
  da::SetOutputSize(5120, 1440);
  request = da::GetRequest();
  CHECK(request.mode == da::Mode::kAuto);
  CHECK(request.ratio == Ratio{32, 9});

  // The same shape at another size leaves the generation; another shape changes it.
  uint32_t generation = da::GetGeneration();
  da::SetOutputSize(2560, 720);
  CHECK(da::GetGeneration() == generation);
  da::SetOutputSize(3440, 1440);
  CHECK(da::GetGeneration() != generation);
  CHECK(da::GetRequest().ratio == Ratio{43, 18});
  // A zero-area surface (minimized) keeps the last size.
  da::SetOutputSize(0, 0);
  CHECK(da::GetRequest().ratio == Ratio{43, 18});

  generation = da::GetGeneration();
  REQUIRE(rex::cvar::SetFlagByName("display_aspect", "21:9"));
  request = da::GetRequest();
  CHECK(request.generation != generation);
  CHECK(request.mode == da::Mode::kFixed);
  CHECK(request.ratio == Ratio{7, 3});

  // A value that isn't a ratio is the original shape.
  REQUIRE(rex::cvar::SetFlagByName("display_aspect", "wide"));
  CHECK(da::GetRequest().mode == da::Mode::kOriginal);

  REQUIRE(rex::cvar::SetFlagByName("display_aspect", "original"));
}

TEST_CASE("display_aspect auto takes resolution's shape in borderless fullscreen",
          "[display_aspect]") {
  REQUIRE(rex::cvar::SetFlagByName("display_aspect", "auto"));
  REQUIRE(rex::cvar::SetFlagByName("resolution", "1920x1080"));
  // Borderless on an ultrawide desktop: the chosen 16:9 size is the picture's shape.
  da::SetOutputSize(3440, 1440, true);
  CHECK(da::GetRequest().ratio == Ratio{16, 9});
  // Windowed (or exclusive): the surface, which a resized window changes.
  uint32_t generation = da::GetGeneration();
  da::SetOutputSize(3440, 1440, false);
  CHECK(da::GetGeneration() != generation);
  CHECK(da::GetRequest().ratio == Ratio{43, 18});
  // Borderless again, then resolution changed: a new generation, the new shape.
  da::SetOutputSize(3440, 1440, true);
  generation = da::GetGeneration();
  REQUIRE(rex::cvar::SetFlagByName("resolution", "2560x1080"));
  CHECK(da::GetGeneration() != generation);
  CHECK(da::GetRequest().ratio == Ratio{64, 27});
  // No resolution: the display.
  REQUIRE(rex::cvar::SetFlagByName("resolution", ""));
  CHECK(da::GetRequest().ratio == Ratio{43, 18});
  // A fixed ratio ignores both.
  REQUIRE(rex::cvar::SetFlagByName("resolution", "1920x1080"));
  REQUIRE(rex::cvar::SetFlagByName("display_aspect", "32:9"));
  CHECK(da::GetRequest().ratio == Ratio{32, 9});

  REQUIRE(rex::cvar::SetFlagByName("resolution", ""));
  REQUIRE(rex::cvar::SetFlagByName("display_aspect", "original"));
  da::SetOutputSize(1920, 1080, false);
}

TEST_CASE("display_aspect title frame aspect", "[display_aspect]") {
  da::SetTitleFrameAspect({86, 36});
  CHECK(da::GetTitleFrameAspect() == Ratio{43, 18});
  da::SetTitleFrameAspect({0, 9});
  CHECK_FALSE(da::GetTitleFrameAspect().valid());
}

TEST_CASE("display_aspect overlay region follows ui_overlay_max_aspect", "[display_aspect]") {
  REQUIRE(rex::cvar::SetFlagByName("ui_overlay_max_aspect", "16:9"));
  CHECK(da::OverlayRegion(5120.0f, 1440.0f).width == Catch::Approx(2560.0f));
  REQUIRE(rex::cvar::SetFlagByName("ui_overlay_max_aspect", ""));
  CHECK(da::OverlayRegion(5120.0f, 1440.0f).width == 5120.0f);
  REQUIRE(rex::cvar::SetFlagByName("ui_overlay_max_aspect", "16:9"));
}
