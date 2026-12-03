/**
 * @file        rex/graphics/tiled_draw_survey.h
 * @brief       Census of draws repeated across the tiles of a predicated
 *              tiling frame (gpu_tiled_draw_survey)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * A frame bigger than EDRAM (720p with MSAA) is drawn in tiles: Direct3D
 * replays the same command stream once per tile with SET_BIN_SELECT choosing
 * the tile, and predicated draws run where their bin mask has the tile's bit.
 * A draw crossing a tile boundary is issued once per tile it touches. ReGPU's
 * "tile merge" (FH1-ReImagined/ReGPU 59148ac, 564253b) draws the first tile
 * over the whole frame and drops the later tiles' draws the first one already
 * drew (FM2: ~63 -> ~75 fps). This census measures what that could remove
 * here before any of it is built (doc 21 NV22): the predicated draws a frame,
 * the tiles, and the draws whose key (what they draw) ran under another tile's
 * bin select earlier in the frame, with their command processor time.
 */

#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <fmt/format.h>

namespace rex::graphics {

class TiledDrawSurvey {
 public:
  // A draw the command processor issued (not a resolve). `predicated`: its
  // packet had the predicate bit (it passed the bin check to get here). `key`:
  // what it draws (initiator, index buffer, shaders, first vertex buffer).
  // `ticks`: the command processor's time in the draw.
  void Observe(bool predicated, uint64_t bin_select, uint64_t key, uint64_t ticks) {
    ++draws_;
    draw_ticks_ += ticks;
    if (!predicated) {
      return;
    }
    ++predicated_draws_;
    frame_bin_selects_.insert(bin_select);
    auto [it, inserted] = frame_first_bin_select_.try_emplace(key, bin_select);
    if (!inserted && it->second != bin_select) {
      ++repeated_draws_;
      repeated_ticks_ += ticks;
    }
  }

  // At each swap: the keys and tiles are per frame.
  void EndFrame() {
    if (frame_bin_selects_.size() > 1) {
      ++tiled_frames_;
      tiles_ += frame_bin_selects_.size();
    }
    frame_bin_selects_.clear();
    frame_first_bin_select_.clear();
  }

  // One line for `frames` frames; empty without draws.
  std::string Format(uint64_t frames, uint64_t tick_frequency) const {
    if (!draws_ || !frames || !tick_frequency) {
      return std::string();
    }
    const double f = double(frames);
    const double ms = 1000.0 / double(tick_frequency) / f;
    return fmt::format(
        "{:.1f} draws a frame ({:.2f} ms), {:.1f} predicated; {} of {} frames tiled, {:.1f} "
        "tiles; {:.1f} draws a frame repeated from an earlier tile ({:.1f}% of draws, {:.2f} ms)",
        double(draws_) / f, double(draw_ticks_) * ms, double(predicated_draws_) / f,
        tiled_frames_, frames, tiled_frames_ ? double(tiles_) / double(tiled_frames_) : 0.0,
        double(repeated_draws_) / f, 100.0 * double(repeated_draws_) / double(draws_),
        double(repeated_ticks_) * ms);
  }

  // The window's counts (not the open frame's keys).
  void ResetCounts() {
    draws_ = 0;
    draw_ticks_ = 0;
    predicated_draws_ = 0;
    repeated_draws_ = 0;
    repeated_ticks_ = 0;
    tiled_frames_ = 0;
    tiles_ = 0;
  }

  uint64_t draws() const { return draws_; }
  uint64_t predicated_draws() const { return predicated_draws_; }
  uint64_t repeated_draws() const { return repeated_draws_; }
  uint64_t repeated_ticks() const { return repeated_ticks_; }
  uint64_t tiled_frames() const { return tiled_frames_; }
  uint64_t tiles() const { return tiles_; }

 private:
  uint64_t draws_ = 0;
  uint64_t draw_ticks_ = 0;
  uint64_t predicated_draws_ = 0;
  uint64_t repeated_draws_ = 0;
  uint64_t repeated_ticks_ = 0;
  uint64_t tiled_frames_ = 0;
  uint64_t tiles_ = 0;
  std::unordered_set<uint64_t> frame_bin_selects_;
  // Per key, the bin select of its first draw in the frame.
  std::unordered_map<uint64_t, uint64_t> frame_first_bin_select_;
};

}  // namespace rex::graphics
