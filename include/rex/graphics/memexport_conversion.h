/**
 * @file        rex/graphics/memexport_conversion.h
 * @brief       Reference of the memory export channel conversions both shader
 *              translators emit (has207/xenia-edge 16d0a9e10, d8faca568,
 *              6ce8a679e, from xenios-jp's results)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>

namespace rex::graphics::memexport {

// A NaN converts like an infinity of its sign.
inline float SaturateNaN(float value) {
  if (!std::isnan(value)) {
    return value;
  }
  return (std::bit_cast<uint32_t>(value) >> 31) ? -INFINITY : INFINITY;
}

// A normalized channel of `width` bits: the value clamped to [-1, 1] (signed)
// or [0, 1], truncated to 23 fractional bits (q), then q * (2^m - 1) / 2^23 (m
// the magnitude bits) rounded exactly, ties toward positive infinity. Computed
// as the translators do, in 32-bit integers: the quotient q >> (23 - m) plus
// ((remainder << m) - q + 2^22) >> 23 (both shifts arithmetic).
inline int32_t NormalizeFixed(float value, uint32_t width, bool is_signed) {
  float clamped = std::clamp(SaturateNaN(value), is_signed ? -1.0f : 0.0f, 1.0f);
  int32_t q = int32_t(clamped * 0x1p23f);
  uint32_t magnitude_bits = width - uint32_t(is_signed);
  uint32_t quotient_shift = 23 - magnitude_bits;
  int32_t quotient = q >> quotient_shift;
  int32_t remainder = q & int32_t((uint32_t(1) << quotient_shift) - 1);
  int32_t correction = ((remainder << magnitude_bits) - q + (int32_t(1) << 22)) >> 23;
  return quotient + correction;
}

// An integer channel of `width` bits, clamped to its range, rounded half up
// from its exact fraction: one step past the integral part when the fraction
// reaches 0.5, away from zero for a negative value only from
// 0.5 + 2^(width - 24).
inline int32_t RoundInteger(float value, uint32_t width, bool is_signed) {
  float minimum = is_signed ? -float(uint32_t(1) << (width - 1)) : 0.0f;
  float maximum = float((uint32_t(1) << (width - uint32_t(is_signed))) - 1);
  float clamped = std::clamp(SaturateNaN(value), minimum, maximum);
  float integral = std::trunc(clamped);
  float fraction = std::fabs(clamped - integral);
  bool negative = clamped < 0.0f;
  float threshold = negative ? 0.5f + float(uint32_t(1) << width) * 0x1p-24f : 0.5f;
  float step = fraction >= threshold ? (negative ? -1.0f : 1.0f) : 0.0f;
  return int32_t(integral + step);
}

}  // namespace rex::graphics::memexport
