/**
 * @file        audio/channel_meter.h
 * @brief       Allocation-free measurement of guest channels and converted output
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>

#include <rex/types.h>

namespace rex::audio {

class ChannelMeter {
 public:
  // Guest input is six planar BE float channels; output is the actual
  // interleaved LE/native float mix after gain and limiting, before mute.
  // Neither buffer is modified. One instance per audio driver/callback stream.
  bool AddFrame(std::span<const float> guest, std::span<const float> output,
                uint8_t output_channels) {
    if ((output_channels != 2 && output_channels != 6) || guest.empty() || guest.size() % 6 ||
        output.size() != guest.size() / 6 * output_channels) {
      return false;
    }
    if (output_channels_ != output_channels) {
      Reset();
      output_channels_ = output_channels;
    }
    const size_t samples = guest.size() / 6;
    for (size_t i = 0; i < samples; ++i) {
      for (size_t channel = 0; channel < 6; ++channel) {
        Add(channel, rex::byte_swap(guest[channel * samples + i]));
      }
      for (size_t channel = 0; channel < output_channels; ++channel) {
        Add(6 + channel, output[i * output_channels + channel]);
      }
    }
    samples_ += samples;
    return true;
  }

  void Reset() { *this = {}; }
  uint64_t samples() const { return samples_; }
  uint8_t output_channels() const { return output_channels_; }
  double mean_square(size_t channel) const {
    return samples_ ? sums_[channel] / double(samples_) : 0.0;
  }
  float peak(size_t channel) const { return peaks_[channel]; }
  static double RmsDb(double mean_square) {
    return mean_square > 1e-12 ? 10.0 * std::log10(mean_square) : -120.0;
  }
  static double PeakDb(float peak) { return peak > 1e-6f ? 20.0 * std::log10(peak) : -120.0; }

 private:
  void Add(size_t channel, float sample) {
    if (!std::isfinite(sample))
      sample = 0.0f;
    sums_[channel] += double(sample) * double(sample);
    peaks_[channel] = std::max(peaks_[channel], std::abs(sample));
  }
  std::array<double, 12> sums_{};
  std::array<float, 12> peaks_{};
  uint64_t samples_ = 0;
  uint8_t output_channels_ = 0;
};

}  // namespace rex::audio
