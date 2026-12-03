/**
 * @file        ui/physical_keyboard.h
 * @brief       The keyboard's held keys, read from the platform for a focused window
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              Derived from 2023PerfectDark/Perfect-Dark-Zero-Reinstated v143
 *              (include/rex/ui/physical_keyboard.h), MIT License.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>

namespace rex::ui {

class Window;

// Keyboard keys among the 256 virtual keys. The pointer buttons (1, 2, 4-6)
// and the MnK driver's wheel keys (0x0E, 0x0F) are not keyboard levels, and
// the side-specific Shift, Ctrl and Alt (0xA0-0xA5) are never sent:
// TranslateSDLScancode gives the generic ones, so a side-specific level would
// never see its release.
constexpr bool IsPhysicalKeyboardKey(uint16_t key) {
  return key > 0 && key < 256 && key != 0x01 && key != 0x02 && key != 0x04 && key != 0x05 &&
         key != 0x06 && key != 0x0E && key != 0x0F && !(key >= 0xA0 && key <= 0xA5);
}

// UI thread only. The keyboard keys held now, by virtual key, while `window`
// has the keyboard focus; false (and none held) otherwise. On Windows the
// system's key state, which SDL does not read back when the focus returns
// (its key state was reset at the loss); elsewhere SDL's. Levels only: a
// caller must not turn them into presses, taps or clicks.
bool QueryFocusedPhysicalKeyboard(const Window& window, bool (&keys)[256]);

// Any thread. Whether keyboard key `key` is held now, for a key put back from
// QueryFocusedPhysicalKeyboard: SDL drops a key-up for a key it holds as up,
// and on Windows it holds every key as up after the focus returns, so the
// release of such a key may never be sent (until the key repeat sends a press
// first). Elsewhere SDL reads its state back and sends the releases: true.
bool IsPhysicalKeyHeld(uint16_t key);

}  // namespace rex::ui
