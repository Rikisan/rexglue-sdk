/**
 * @file        input/mnk/focus_recovery.h
 * @brief       MnK: the held keys put back when the window gets the focus again
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              Derived from 2023PerfectDark/Perfect-Dark-Zero-Reinstated v143
 *              (include/rex/input/mnk/focus_recovery.h), MIT License.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>

#include <rex/ui/physical_keyboard.h>

namespace rex::input::mnk {

// The keyboard's levels as `physical` holds them, never fresh presses: the
// keys held across a focus loss are down again, without a tap, and the rest
// are up (SDL already released every key at the loss, and keys let go in the
// other window are not held). A key held without a press order gets one, so
// of two opposite stick keys the one pressed last keeps winning.
inline void RestoreKeyboardLevels(const bool (&physical)[256], bool (&down)[256],
                                  bool (&tapped)[256], uint32_t (&press_order)[256],
                                  uint32_t& press_sequence) {
  for (uint16_t key = 0; key < 256; ++key) {
    down[key] = rex::ui::IsPhysicalKeyboardKey(key) && physical[key];
    tapped[key] = false;
    if (down[key] && !press_order[key]) {
      press_order[key] = ++press_sequence;
    }
  }
}

}  // namespace rex::input::mnk
