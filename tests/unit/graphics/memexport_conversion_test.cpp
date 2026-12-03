/**
 * @file        graphics/memexport_conversion_test.cpp
 * @brief       Memory export channel conversions (the reference both shader
 *              translators implement)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <limits>

#include <rex/graphics/memexport_conversion.h>

using rex::graphics::memexport::NormalizeFixed;
using rex::graphics::memexport::RoundInteger;
using rex::graphics::memexport::SaturateNaN;

namespace {

constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();

// floor(a / b) for b > 0.
int64_t FloorDiv(int64_t a, int64_t b) {
  return a >= 0 ? a / b : -((-a + b - 1) / b);
}

}  // namespace

// edge 6ce8a679e: the 32-bit integer split of q * (2^m - 1) / 2^23 must round
// as the exact value does, ties toward positive infinity, for every q.
TEST_CASE("Normalized memexport channels round the exact fixed-point value",
          "[graphics][memexport]") {
  for (uint32_t width : {2u, 4u, 5u, 6u, 8u, 10u, 11u, 16u}) {
    for (bool is_signed : {false, true}) {
      int64_t magnitude = (int64_t(1) << (width - uint32_t(is_signed))) - 1;
      int64_t q_min = is_signed ? -(int64_t(1) << 23) : 0;
      size_t mismatches = 0, checked = 0;
      auto check = [&](int64_t q) {
        float value = float(q) * 0x1p-23f;  // Exact: |q| <= 2^23.
        int64_t expected = FloorDiv(q * magnitude + (int64_t(1) << 22), int64_t(1) << 23);
        mismatches += NormalizeFixed(value, width, is_signed) != expected;
        ++checked;
      };
      // Every 251st q, and every q around the ties and the ends.
      for (int64_t q = q_min; q <= (int64_t(1) << 23); q += 251) {
        check(q);
      }
      for (int64_t k = -magnitude; k <= magnitude; k += std::max<int64_t>(1, magnitude / 64)) {
        // q just around (k + 0.5) / magnitude * 2^23.
        int64_t tie = FloorDiv((2 * k + 1) * (int64_t(1) << 22), magnitude);
        for (int64_t q = tie - 2; q <= tie + 2; ++q) {
          if (q >= q_min && q <= (int64_t(1) << 23)) {
            check(q);
          }
        }
      }
      check(q_min);
      check(int64_t(1) << 23);
      INFO("width " << width << (is_signed ? " signed" : " unsigned") << ", " << checked
                    << " values");
      CHECK(mismatches == 0);
    }
  }
}

TEST_CASE("Normalized memexport channels at the ends, halves and NaN", "[graphics][memexport]") {
  CHECK(NormalizeFixed(1.0f, 8, false) == 255);
  CHECK(NormalizeFixed(0.0f, 8, false) == 0);
  CHECK(NormalizeFixed(-0.5f, 8, false) == 0);
  CHECK(NormalizeFixed(2.0f, 8, false) == 255);
  // 127.5 ties up.
  CHECK(NormalizeFixed(0.5f, 8, false) == 128);
  CHECK(NormalizeFixed(1.0f, 8, true) == 127);
  CHECK(NormalizeFixed(-1.0f, 8, true) == -127);
  CHECK(NormalizeFixed(-2.0f, 8, true) == -127);
  // -63.5 ties toward positive infinity.
  CHECK(NormalizeFixed(-0.5f, 8, true) == -63);
  CHECK(NormalizeFixed(1.0f, 16, false) == 65535);
  CHECK(NormalizeFixed(-1.0f, 16, true) == -32767);
  CHECK(NormalizeFixed(1.0f, 2, true) == 1);
  CHECK(NormalizeFixed(-1.0f, 2, true) == -1);
  // A NaN saturates by its sign, like an infinity (edge d8faca568).
  CHECK(NormalizeFixed(kNaN, 8, false) == 255);
  CHECK(NormalizeFixed(-kNaN, 8, false) == 0);
  CHECK(NormalizeFixed(-kNaN, 8, true) == -127);
}

// edge 16d0a9e10, d8faca568.
TEST_CASE("Integer memexport channels saturate and round half up", "[graphics][memexport]") {
  // Saturation to the channel's range, not wrapping.
  CHECK(RoundInteger(300.0f, 8, false) == 255);
  CHECK(RoundInteger(-5.0f, 8, false) == 0);
  CHECK(RoundInteger(200.0f, 8, true) == 127);
  CHECK(RoundInteger(-200.0f, 8, true) == -128);
  CHECK(RoundInteger(70000.0f, 16, false) == 65535);
  CHECK(RoundInteger(-40000.0f, 16, true) == -32768);
  // Half up.
  CHECK(RoundInteger(2.5f, 8, false) == 3);
  CHECK(RoundInteger(2.4999998f, 8, false) == 2);
  // A value just below 0.5 doesn't round to 1 (0.49999997 + 0.5 is 1 in float).
  CHECK(RoundInteger(0.49999997f, 8, false) == 0);
  // A negative value steps away from zero only from 0.5 + 2^(width - 24).
  CHECK(RoundInteger(-2.5f, 8, true) == -2);
  CHECK(RoundInteger(-2.5f - 0x1p-17f, 8, true) == -2);
  CHECK(RoundInteger(-2.5f - 0x1p-16f, 8, true) == -3);
  CHECK(RoundInteger(-2.75f, 8, true) == -3);
  // NaNs saturate by sign.
  CHECK(RoundInteger(kNaN, 8, false) == 255);
  CHECK(RoundInteger(-kNaN, 8, true) == -128);
}

TEST_CASE("A memexport NaN becomes the infinity of its sign", "[graphics][memexport]") {
  CHECK(SaturateNaN(kNaN) == std::numeric_limits<float>::infinity());
  CHECK(SaturateNaN(-kNaN) == -std::numeric_limits<float>::infinity());
  CHECK(SaturateNaN(1.5f) == 1.5f);
}
