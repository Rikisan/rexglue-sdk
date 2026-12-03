/**
 * @file        graphics/draw_resolution_scale_request.h
 * @brief       The pending draw resolution scale request of the command processors
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <atomic>
#include <cstdint>

namespace rex::graphics {

// CommandProcessor::RequestDrawResolutionScale's request, packed as
// x | y << 8 | force_rebuild << 16 | kDrawResolutionScaleRequestValid; 0 if
// none. Written by any thread (cvar change callbacks), taken by the command
// processor at the end of a frame.
constexpr uint32_t kDrawResolutionScaleRequestForceRebuild = UINT32_C(1) << 16;
constexpr uint32_t kDrawResolutionScaleRequestValid = UINT32_C(1) << 17;

constexpr uint32_t PackDrawResolutionScaleRequest(uint32_t x, uint32_t y, bool force_rebuild) {
  return (x & 0xFF) | ((y & 0xFF) << 8) | (force_rebuild ? kDrawResolutionScaleRequestForceRebuild : 0) |
         kDrawResolutionScaleRequestValid;
}

// The request replacing `pending` (not taken yet): the newest scale, still
// rebuilding if either asked for it. A forced rebuild (the same scale, other
// resources) is not lost when a plain request arrives before it is taken.
constexpr uint32_t MergeDrawResolutionScaleRequest(uint32_t pending, uint32_t x, uint32_t y,
                                                   bool force_rebuild) {
  return PackDrawResolutionScaleRequest(
      x, y, force_rebuild || (pending & kDrawResolutionScaleRequestForceRebuild) != 0);
}

inline void StoreDrawResolutionScaleRequest(std::atomic<uint32_t>& pending, uint32_t x, uint32_t y,
                                            bool force_rebuild) {
  uint32_t previous = pending.load(std::memory_order_acquire);
  while (!pending.compare_exchange_weak(previous,
                                        MergeDrawResolutionScaleRequest(previous, x, y, force_rebuild),
                                        std::memory_order_release, std::memory_order_acquire)) {
  }
}

}  // namespace rex::graphics
