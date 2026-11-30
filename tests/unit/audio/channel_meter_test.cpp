/**
 * @file        audio/channel_meter_test.cpp
 * @brief       Channel levels, endian layout and actual limited output diagnostics
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <limits>
#include <vector>

#include <rex/audio/channel_meter.h>
#include <rex/audio/conversion.h>

using rex::audio::ChannelMeter;

TEST_CASE("Audio meter observes planar BE guest and actual interleaved output", "[audio][pdzr]") {
  const std::array<float, 12> guest{rex::byte_swap(1.0f),
                                    rex::byte_swap(-1.0f),
                                    rex::byte_swap(0.5f),
                                    rex::byte_swap(-0.5f),
                                    rex::byte_swap(0.25f),
                                    rex::byte_swap(-0.25f),
                                    0,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0};
  const std::array<float, 4> output{0.5f, -0.25f, -0.5f, 0.25f};
  ChannelMeter meter;
  REQUIRE(meter.AddFrame(guest, output, 2));
  CHECK(meter.samples() == 2);
  CHECK(meter.mean_square(0) == 1.0);
  CHECK(meter.mean_square(1) == 0.25);
  CHECK(meter.mean_square(2) == 0.0625);
  CHECK(meter.mean_square(6) == 0.25);
  CHECK(meter.mean_square(7) == 0.0625);
  CHECK(meter.peak(6) == 0.5f);
  CHECK(meter.peak(7) == 0.25f);
  CHECK(ChannelMeter::RmsDb(meter.mean_square(6)) == Catch::Approx(-6.0205999));
  CHECK(ChannelMeter::PeakDb(meter.peak(7)) == Catch::Approx(-12.0411998));
}

TEST_CASE("Audio meter measures the real stereo limiter without changing its samples",
          "[audio][pdzr]") {
  std::array<float, 24> guest{};
  for (size_t i = 0; i < 4; ++i)
    guest[i] = rex::byte_swap(4.0f);
  std::array<float, 8> output{};
  rex::audio::conversion::sequential_6_BE_to_interleaved_2_LE_limited(
      output.data(), guest.data(), 4, {.center = 0, .surround = 0, .lfe = 0, .scale = 1}, 2.0f);
  const auto original_guest = guest;
  const auto original_output = output;
  ChannelMeter meter;
  REQUIRE(meter.AddFrame(guest, output, 2));
  CHECK(meter.peak(0) == 4.0f);
  CHECK(meter.peak(6) == output[0]);
  CHECK(meter.peak(6) <= 1.0f);
  CHECK(meter.peak(7) == 0.0f);
  CHECK(guest == original_guest);
  CHECK(output == original_output);
}

TEST_CASE("Audio meter windows and driver instances remain independent", "[audio][pdzr]") {
  std::array<float, 6 * 256> guest{};
  std::array<float, 2 * 256> output{};
  output.fill(0.5f);
  ChannelMeter first, second;
  for (int frame = 0; frame < 19; ++frame)
    REQUIRE(first.AddFrame(guest, output, 2));
  CHECK(first.samples() == 4864);  // 101.333 ms at 48 kHz, not exactly 100 ms.
  CHECK(first.mean_square(6) == 0.25);
  CHECK(second.samples() == 0);
  first.Reset();
  CHECK(first.samples() == 0);
  CHECK(first.peak(6) == 0.0f);
  CHECK(first.mean_square(6) == 0.0);
  CHECK(ChannelMeter::RmsDb(0) == -120.0);
  CHECK(ChannelMeter::PeakDb(0) == -120.0);
}

TEST_CASE("Audio meter handles six-channel output and resets on layout changes", "[audio][pdzr]") {
  std::array<float, 6> guest{};
  std::array<float, 6> surround{1, 0.5f, 0.25f, 0.125f, -0.5f, -1};
  std::array<float, 2> stereo{0.125f, 0.25f};
  ChannelMeter meter;
  REQUIRE(meter.AddFrame(guest, surround, 6));
  for (size_t ch = 0; ch < 6; ++ch) {
    CHECK(meter.peak(6 + ch) == std::abs(surround[ch]));
    CHECK(meter.mean_square(6 + ch) == double(surround[ch]) * surround[ch]);
  }
  REQUIRE(meter.AddFrame(guest, stereo, 2));
  CHECK(meter.samples() == 1);
  CHECK(meter.output_channels() == 2);
  CHECK(meter.peak(6) == 0.125f);
  CHECK(meter.peak(11) == 0.0f);
}

TEST_CASE("Audio meter sanitizes diagnostic levels and rejects malformed layouts",
          "[audio][pdzr]") {
  std::array<float, 6> guest{};
  guest[0] = rex::byte_swap(std::numeric_limits<float>::quiet_NaN());
  guest[1] = rex::byte_swap(std::numeric_limits<float>::infinity());
  std::array<float, 2> output{std::numeric_limits<float>::quiet_NaN(),
                              -std::numeric_limits<float>::infinity()};
  ChannelMeter meter;
  REQUIRE(meter.AddFrame(guest, output, 2));
  for (size_t ch = 0; ch < 8; ++ch) {
    CHECK(meter.mean_square(ch) == 0.0);
    CHECK(meter.peak(ch) == 0.0f);
  }
  CHECK_FALSE(meter.AddFrame({}, {}, 2));
  CHECK_FALSE(meter.AddFrame(guest, output, 6));
  CHECK_FALSE(meter.AddFrame(guest, output, 1));
  CHECK(meter.samples() == 1);
}
