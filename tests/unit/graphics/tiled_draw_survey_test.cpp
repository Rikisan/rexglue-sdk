/**
 * @file        graphics/tiled_draw_survey_test.cpp
 * @brief       gpu_tiled_draw_survey: draws repeated across predicated tiles
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <string>

#include <rex/graphics/tiled_draw_survey.h>

using namespace rex::graphics;

TEST_CASE("Tiled draw survey counts the draws an earlier tile drew", "[graphics][survey]") {
  TiledDrawSurvey survey;
  // Two tiles: draws 1 and 2 in the first, 2 (crossing the boundary) and 3 in
  // the second, then an unpredicated draw (the resolve pass).
  survey.Observe(true, 1, 1, 10);
  survey.Observe(true, 1, 2, 10);
  survey.Observe(true, 2, 2, 7);
  survey.Observe(true, 2, 3, 10);
  survey.Observe(false, 2, 2, 5);
  // The same key twice in one tile is not a tile repeat.
  survey.Observe(true, 2, 3, 10);
  survey.EndFrame();
  CHECK(survey.draws() == 6);
  CHECK(survey.predicated_draws() == 5);
  CHECK(survey.repeated_draws() == 1);
  CHECK(survey.repeated_ticks() == 7);
  CHECK(survey.tiled_frames() == 1);
  CHECK(survey.tiles() == 2);

  // Keys are per frame: the next frame's first tile repeats nothing.
  survey.Observe(true, 1, 2, 10);
  survey.EndFrame();
  CHECK(survey.repeated_draws() == 1);
  CHECK(survey.tiled_frames() == 1);
  CHECK_FALSE(survey.Format(2, 1000).empty());

  survey.ResetCounts();
  CHECK(survey.draws() == 0);
  CHECK(survey.Format(1, 1000).empty());
}
