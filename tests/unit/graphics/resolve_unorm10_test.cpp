/**
 * @file        graphics/resolve_unorm10_test.cpp
 * @brief       The 10-bit integer average of 8_8_8_8 and 2_10_10_10 resolves
 *              (src/graphics/shaders/resolve_unorm.xesli) against its
 *              per-channel definition
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <random>
#include <utility>

namespace {

// The shader's functions (resolve_unorm.xesli, edge 941f3429e), line by line:
// red and blue share one pair of 16-bit lanes, green and alpha the other.
struct Lanes {
  uint32_t x, y;
};

Lanes UnpackUnorm10(uint32_t packed, uint32_t format) {
  if (format == 0u) {
    uint32_t x = packed & 0x00FF00FFu, y = (packed >> 8u) & 0x00FF00FFu;
    return {(x << 2u) | ((x >> 6u) & 0x00030003u), (y << 2u) | ((y >> 6u) & 0x00030003u)};
  }
  return {(packed & 1023u) | ((packed >> 4u) & 0x03FF0000u),
          ((packed >> 10u) & 1023u) | (((packed >> 30u) * 341u) << 16u)};
}

uint32_t PackUnorm10(Lanes sum, uint32_t format, uint32_t sample_count_log2) {
  sum.x >>= sample_count_log2;
  sum.y >>= sample_count_log2;
  if (format == 0u) {
    return ((sum.x >> 2u) & 0x00FF00FFu) | (((sum.y >> 2u) & 0x00FF00FFu) << 8u);
  }
  return (sum.x & 1023u) | ((sum.y & 1023u) << 10u) | ((sum.x & 0x03FF0000u) << 4u) |
         ((sum.y >> 24u) << 30u);
}

uint32_t SwapRedBlue(uint32_t packed, uint32_t format) {
  uint32_t rb_shift = format == 0u ? 16u : 20u;
  uint32_t mask = format == 0u ? 255u : 1023u;
  uint32_t swap = (packed ^ (packed >> rb_shift)) & mask;
  return packed ^ (swap | (swap << rb_shift));
}

uint32_t ShaderAverage(const uint32_t* samples, uint32_t sample_count_log2, uint32_t format,
                       bool swap_rb) {
  Lanes sum = {0, 0};
  for (uint32_t i = 0; i < (1u << sample_count_log2); ++i) {
    Lanes lanes = UnpackUnorm10(samples[i], format);
    sum.x += lanes.x;
    sum.y += lanes.y;
  }
  uint32_t packed = PackUnorm10(sum, format, sample_count_log2);
  return swap_rb ? SwapRedBlue(packed, format) : packed;
}

// An n-bit unorm value widened to 10 bits by repeating its bits from the top
// (8 bits: v << 2 | v >> 6; 2 bits: v * 341).
uint32_t Widen10(uint32_t value, uint32_t width) {
  uint32_t result = 0;
  for (int32_t shift = 10 - int32_t(width);; shift -= int32_t(width)) {
    result |= shift >= 0 ? value << shift : value >> -shift;
    if (shift <= 0) {
      return result;
    }
  }
}

// The definition: each channel widened to 10 bits, the samples averaged with
// truncation, the destination's top bits kept.
uint32_t ReferenceAverage(const uint32_t* samples, uint32_t sample_count_log2, uint32_t format,
                          bool swap_rb) {
  const std::array<uint32_t, 4> widths =
      format == 0u ? std::array<uint32_t, 4>{8, 8, 8, 8} : std::array<uint32_t, 4>{10, 10, 10, 2};
  uint32_t result = 0, offset = 0;
  std::array<uint32_t, 4> channels = {};
  for (uint32_t c = 0; c < 4; ++c) {
    uint32_t width = widths[c];
    uint32_t sum = 0;
    for (uint32_t i = 0; i < (1u << sample_count_log2); ++i) {
      uint32_t value = (samples[i] >> offset) & ((1u << width) - 1);
      sum += Widen10(value, width);
    }
    channels[c] = (sum >> sample_count_log2) >> (10 - width);
    offset += width;
  }
  if (swap_rb) {
    std::swap(channels[0], channels[2]);
  }
  offset = 0;
  for (uint32_t c = 0; c < 4; ++c) {
    result |= channels[c] << offset;
    offset += widths[c];
  }
  return result;
}

}  // namespace

TEST_CASE("8_8_8_8 and 2_10_10_10 resolves average in 10-bit integers", "[graphics][resolve]") {
  std::mt19937 random(0x941F3429u);
  for (uint32_t format : {0u, 2u}) {
    for (uint32_t sample_count_log2 : {1u, 2u}) {
      for (bool swap_rb : {false, true}) {
        size_t mismatches = 0;
        for (uint32_t trial = 0; trial < 20000; ++trial) {
          uint32_t samples[4];
          for (uint32_t& sample : samples) {
            sample = random();
          }
          // Also the extremes of every channel.
          if (trial < 16) {
            for (uint32_t i = 0; i < 4; ++i) {
              samples[i] = (trial >> i) & 1 ? 0xFFFFFFFFu : 0u;
            }
          }
          mismatches += ShaderAverage(samples, sample_count_log2, format, swap_rb) !=
                        ReferenceAverage(samples, sample_count_log2, format, swap_rb);
        }
        INFO("format " << format << ", " << (1u << sample_count_log2) << " samples"
                       << (swap_rb ? ", red / blue swapped" : ""));
        CHECK(mismatches == 0);
      }
    }
  }
}

TEST_CASE("The 10-bit resolve average truncates", "[graphics][resolve]") {
  // 8_8_8_8: red 0 and 1 widen to 0 and 4, average 2, top 8 bits 0 (a float
  // average of 0 and 1/255 rounds 0.5 to 1).
  const uint32_t two[2] = {0x00000000u, 0x00000001u};
  CHECK(ShaderAverage(two, 1, 0, false) == 0x00000000u);
  // Alpha 2 bits of 2_10_10_10: 3 and 0 widen to 1023 and 0, average 511,
  // top 2 bits 1.
  const uint32_t alphas[2] = {0xC0000000u, 0x00000000u};
  CHECK(ShaderAverage(alphas, 1, 2, false) == 0x40000000u);
}
