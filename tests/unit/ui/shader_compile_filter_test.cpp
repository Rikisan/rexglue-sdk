/**
 * @file        ui/shader_compile_filter_test.cpp
 * @brief       Tests of when the shader compilation indicator shows and hides
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <chrono>

#include <rex/ui/shader_compile_activity.h>

using rex::ui::ShaderCompileFilter;
using namespace std::chrono_literals;

namespace {
using TimePoint = ShaderCompileFilter::Clock::time_point;
const TimePoint t0(100s);

// Frames every 16 ms from `from` to `from + length`, all busy or all idle; the last result.
bool Run(ShaderCompileFilter& filter, TimePoint from, std::chrono::milliseconds length, bool busy) {
  bool shown = false;
  for (TimePoint t = from; t <= from + length; t += 16ms) {
    shown = filter.Update(t, busy);
  }
  return shown;
}
}  // namespace

TEST_CASE("A short burst of shader work shows nothing", "[ui]") {
  ShaderCompileFilter filter;
  CHECK_FALSE(Run(filter, t0, 400ms, true));
  CHECK_FALSE(Run(filter, t0 + 416ms, 2s, false));
}

TEST_CASE("Lasting shader work shows after half a second, and for 1.5 s at least", "[ui]") {
  ShaderCompileFilter filter;
  CHECK_FALSE(Run(filter, t0, 480ms, true));
  CHECK_FALSE(filter.Update(t0 + 496ms, true));
  CHECK(filter.Update(t0 + 512ms, true));
  // Idle right after: still shown until 1.5 s after it appeared.
  CHECK(filter.Update(t0 + 600ms, false));
  CHECK(filter.Update(t0 + 2011ms, false));
  CHECK_FALSE(filter.Update(t0 + 2012ms, false));
}

TEST_CASE("Busy frames up to 300 ms apart count as one stretch of work", "[ui]") {
  ShaderCompileFilter filter;
  CHECK_FALSE(Run(filter, t0, 192ms, true));
  CHECK_FALSE(filter.Update(t0 + 300ms, false));
  CHECK_FALSE(filter.Update(t0 + 450ms, true));
  CHECK(filter.Update(t0 + 500ms, true));

  // A longer gap starts the half second again.
  ShaderCompileFilter restarted;
  CHECK_FALSE(restarted.Update(t0, true));
  CHECK_FALSE(restarted.Update(t0 + 400ms, false));
  CHECK_FALSE(Run(restarted, t0 + 450ms, 400ms, true));
  CHECK(restarted.Update(t0 + 950ms, true));
}
