#pragma once
/**
 * @file        rex/ui/guest_output_liveness.h
 * @brief       Whether guest frames still arrive, so a repaint only the UI asked for can wait
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              Idea from gears-of-war-2-pc-port SDK patch 0106 (BSD 3-Clause,
 *              Copyright (c) 2026 Santiago Quiroz Upegui and the gow2-recomp contributors).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <chrono>

namespace rex::ui {

// Past this gap since the last guest frame the UI repaints on its own again (a paused or
// loading game still animates its overlays).
inline constexpr std::chrono::milliseconds kGuestOutputLiveWindow{100};

template <typename TimePoint>
constexpr bool IsGuestOutputLive(TimePoint now, TimePoint last_guest_frame) {
  return last_guest_frame != TimePoint{} && now >= last_guest_frame &&
         now - last_guest_frame < kGuestOutputLiveWindow;
}

}  // namespace rex::ui
