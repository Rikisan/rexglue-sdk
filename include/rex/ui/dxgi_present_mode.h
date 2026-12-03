/**
 * @file        ui/dxgi_present_mode.h
 * @brief       The sync interval and flags of the DXGI presenters' Present
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>

namespace rex::ui {

// IDXGISwapChain::Present's arguments for the D3D12 and D3D11 presenters,
// without DXGI's headers (the flags map to DXGI_PRESENT_RESTART and
// DXGI_PRESENT_ALLOW_TEARING).
struct DxgiPresentMode {
  uint32_t sync_interval = 0;
  // Discard the presents still queued: the newest image replaces them.
  bool restart = false;
  bool allow_tearing = false;
};

// present_vsync: shown on the display's refresh, in order. DXGI_PRESENT_RESTART
// discards the queued presents, which with a sync interval of 1 dropped frames
// that were already waiting for their refresh (a skip in the motion whenever
// two were queued); tearing is not allowed with a sync interval either.
// Without it: at once (sync interval 0), the newest image replacing queued
// ones, tearing where the swap chain allows it (as Xenia).
constexpr DxgiPresentMode GetDxgiPresentMode(bool present_vsync, bool swap_chain_allows_tearing) {
  if (present_vsync) {
    return DxgiPresentMode{1, false, false};
  }
  return DxgiPresentMode{0, true, swap_chain_allows_tearing};
}

}  // namespace rex::ui
