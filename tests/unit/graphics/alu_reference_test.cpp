/**
 * @file        graphics/alu_reference_test.cpp
 * @brief       Reference semantics of max4, muls_prev2 and cube's major axis
 *              (ShaderInterpreter), which both translators implement
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

#include <rex/graphics/pipeline/shader/interpreter.h>

using rex::graphics::ShaderInterpreter;

namespace {

constexpr float kInf = std::numeric_limits<float>::infinity();
constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();

uint32_t Bits(float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

float FromBits(uint32_t bits) {
  float value;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

float Max4(float x, float y, float z, float w) {
  const float lanes[4] = {x, y, z, w};
  return ShaderInterpreter::Max4(lanes);
}

}  // namespace

// edge cc7d8c583.
TEST_CASE("max4 is the greatest lane", "[graphics][shader][alu]") {
  CHECK(Max4(1.0f, 4.0f, 2.0f, 3.0f) == 4.0f);
  CHECK(Max4(-1.0f, -4.0f, -2.0f, -3.0f) == -1.0f);
  CHECK(Max4(kInf, 1.0f, 2.0f, 3.0f) == kInf);
  CHECK(Max4(1.0f, 2.0f, 3.0f, -kInf) == 3.0f);
}

TEST_CASE("max4 takes a NaN only from W", "[graphics][shader][alu]") {
  // A NaN in W is the result: no lane is >= a NaN.
  CHECK(std::isnan(Max4(1.0f, 2.0f, 3.0f, kNaN)));
  // NaNs in the other lanes are skipped.
  CHECK(Max4(kNaN, 2.0f, 3.0f, 1.0f) == 3.0f);
  CHECK(Max4(1.0f, kNaN, kNaN, 0.5f) == 1.0f);
  CHECK(Max4(kNaN, kNaN, kNaN, 7.0f) == 7.0f);
}

TEST_CASE("max4 keeps the lowest of equal lanes", "[graphics][shader][alu]") {
  // -0 and +0 are equal: X wins, whichever sign it has.
  CHECK(Bits(Max4(-0.0f, 0.0f, 0.0f, 0.0f)) == 0x80000000u);
  CHECK(Bits(Max4(0.0f, -0.0f, -0.0f, -0.0f)) == 0x00000000u);
  CHECK(Bits(Max4(-1.0f, -0.0f, 0.0f, -2.0f)) == 0x80000000u);
}

// edge 8adec000a.
TEST_CASE("muls_prev2 multiplies when ps > -FLT_MAX and src0.b > 0", "[graphics][shader][alu]") {
  CHECK(ShaderInterpreter::MulsPrev2Multiplies(1.0f, 1.0f));
  // The -FLT_MAX "no value" marker and anything below it fail.
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(-FLT_MAX, 1.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(-kInf, 1.0f));
  // A +Inf ps or src0.b passes now (any infinity failed before).
  CHECK(ShaderInterpreter::MulsPrev2Multiplies(kInf, 1.0f));
  CHECK(ShaderInterpreter::MulsPrev2Multiplies(1.0f, kInf));
  // NaNs fail.
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(kNaN, 1.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(1.0f, kNaN));
  // src0.b must be above 0.
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(1.0f, 0.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(1.0f, -0.0f));
  CHECK_FALSE(ShaderInterpreter::MulsPrev2Multiplies(1.0f, -1.0f));
  CHECK(ShaderInterpreter::MulsPrev2Multiplies(-1.0f, FLT_MIN));
}

TEST_CASE("cube doubles the major axis like mul", "[graphics][shader][alu]") {
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(1.5f) == 3.0f);
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(-0.25f) == -0.5f);
  // A zero gives +0.
  CHECK(Bits(ShaderInterpreter::CubeMajorAxisTimes2(0.0f)) == 0x00000000u);
  CHECK(Bits(ShaderInterpreter::CubeMajorAxisTimes2(-0.0f)) == 0x00000000u);
  // An overflow is the largest finite value of its sign.
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(FLT_MAX) == FLT_MAX);
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(-FLT_MAX) == -FLT_MAX);
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(0x1.0p127f) == FLT_MAX);
  // An infinite axis stays infinite.
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(kInf) == kInf);
  CHECK(ShaderInterpreter::CubeMajorAxisTimes2(-kInf) == -kInf);
  // A NaN keeps its bits (sign and payload).
  const float nan = FromBits(0xFFC12345u);
  CHECK(Bits(ShaderInterpreter::CubeMajorAxisTimes2(nan)) == 0xFFC12345u);
}
