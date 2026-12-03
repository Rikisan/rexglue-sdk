/**
 * @file        input/mnk_focus_recovery_test.cpp
 * @brief       Tests for the MnK keys held across a focus loss
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              Derived from 2023PerfectDark/Perfect-Dark-Zero-Reinstated v143
 *              (tests/unit/input/focus_recovery_test.cpp,
 *              focus_recovery_driver_test.cpp), MIT License.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/cvar.h>
#include <rex/input/input.h>
#include <rex/input/mnk/focus_recovery.h>
#include <rex/input/mnk/mnk_input_driver.h>
#include <rex/system/xtypes.h>
#include <rex/ui/physical_keyboard.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/virtual_key.h>

using rex::input::mnk::RestoreKeyboardLevels;
using rex::ui::IsPhysicalKeyboardKey;
using rex::ui::VirtualKey;
using rex::X_RESULT;  // X_ERROR_* expand to it unqualified.

namespace {
// Pointer buttons, the MnK wheel keys and side-specific modifiers.
constexpr uint16_t kNotKeyboardLevels[] = {0x01, 0x02, 0x04, 0x05, 0x06, 0x0E, 0x0F,
                                           0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5};
}  // namespace

TEST_CASE("Only keyboard keys are keyboard levels", "[input][mnk][focus]") {
  for (uint16_t key : kNotKeyboardLevels) {
    CHECK_FALSE(IsPhysicalKeyboardKey(key));
  }
  CHECK_FALSE(IsPhysicalKeyboardKey(0));
  CHECK_FALSE(IsPhysicalKeyboardKey(256));
  for (uint16_t key : {uint16_t('W'), uint16_t(VirtualKey::kShift), uint16_t(VirtualKey::kControl),
                       uint16_t(VirtualKey::kMenu), uint16_t(VirtualKey::kSpace),
                       uint16_t(VirtualKey::kEscape), uint16_t(VirtualKey::kTab)}) {
    CHECK(IsPhysicalKeyboardKey(key));
  }
}

TEST_CASE("A key held across the loss is down again without a tap", "[input][mnk][focus]") {
  bool physical[256] = {}, down[256] = {}, tapped[256] = {};
  uint32_t order[256] = {}, sequence = 12;
  // SDL released W at the loss; it is still held.
  physical['W'] = true;
  order['W'] = 11;
  RestoreKeyboardLevels(physical, down, tapped, order, sequence);
  CHECK(down['W']);
  CHECK_FALSE(tapped['W']);
  CHECK(order['W'] == 11);
  CHECK(sequence == 12);
}

TEST_CASE("Refocusing drops released keys and never restores pointer or wheel keys",
          "[input][mnk][focus]") {
  bool physical[256] = {}, down[256] = {}, tapped[256] = {};
  uint32_t order[256] = {}, sequence = 0;
  down['S'] = tapped['S'] = true;  // Let go in the other window.
  for (uint16_t key : kNotKeyboardLevels) {
    physical[key] = down[key] = tapped[key] = true;
  }
  physical['W'] = true;
  RestoreKeyboardLevels(physical, down, tapped, order, sequence);
  CHECK_FALSE(down['S']);
  CHECK_FALSE(tapped['S']);
  for (uint16_t key : kNotKeyboardLevels) {
    CHECK_FALSE(down[key]);
    CHECK_FALSE(tapped[key]);
  }
  CHECK(down['W']);
  // A held key without an order gets one.
  CHECK(order['W'] == 1);
  CHECK(sequence == 1);
}

TEST_CASE("Refocusing keeps which of two opposite keys was pressed last", "[input][mnk][focus]") {
  bool physical[256] = {}, down[256] = {}, tapped[256] = {};
  uint32_t order[256] = {}, sequence = 20;
  physical['A'] = physical['D'] = true;
  order['A'] = 5;
  order['D'] = 19;
  RestoreKeyboardLevels(physical, down, tapped, order, sequence);
  CHECK(down['A']);
  CHECK(down['D']);
  CHECK(order['D'] > order['A']);
  CHECK(sequence == 20);
}

namespace {

// The real driver, without a window: OnGotFocus then reads no keyboard, and
// the tests hand it the snapshot the window would have given. `held` is the
// keyboard as rex::ui::IsPhysicalKeyHeld would read it.
struct DriverFixture {
  std::vector<std::pair<std::string, std::string>> previous;
  rex::input::mnk::MnkInputDriver driver{nullptr, 0};
  rex::input::DeviceId id{};
  bool held[256] = {};

  void Set(const char* name, const char* value) {
    previous.emplace_back(name, rex::cvar::GetFlagByName(name));
    REQUIRE(rex::cvar::SetFlagByName(name, value));
  }
  DriverFixture() {
    Set("mnk_mode", "true");
    Set("mnk_passthrough", "false");
    Set("mnk_mouse", "false");
    Set("mnk_stick_ramp", "0");
    for (const char* name :
         {"keybind_a", "keybind_b", "keybind_x", "keybind_y", "keybind_left_shoulder",
          "keybind_right_shoulder", "keybind_left_trigger", "keybind_right_trigger",
          "keybind_lstick_press", "keybind_rstick_press", "keybind_back", "keybind_start",
          "keybind_guide", "keybind_dpad_up", "keybind_dpad_down", "keybind_dpad_left",
          "keybind_dpad_right", "keybind_lstick_up", "keybind_lstick_down", "keybind_lstick_left",
          "keybind_lstick_right", "keybind_rstick_up", "keybind_rstick_down",
          "keybind_rstick_left", "keybind_rstick_right"}) {
      Set(name, "");
    }
    Set("keybind_lstick_up", "W");
    Set("keybind_lstick_down", "S");
    Set("keybind_a", "E");
    Set("keybind_back", "Tab");
    Set("keybind_start", "Escape");
    Set("keybind_x", "R");
    Set("keybind_left_trigger", "Q");
    Set("keybind_right_trigger", "LMB");
    Set("keybind_right_shoulder", "Space");
    driver.SetPhysicalKeyHeldQuery([this](uint16_t key) { return held[key]; });
    REQUIRE(driver.Setup() == 0);
    std::vector<rex::input::DeviceInfo> devices;
    driver.EnumerateDevices(devices);
    REQUIRE(devices.size() == 1);
    id = devices.front().id;
  }
  ~DriverFixture() {
    for (auto it = previous.rbegin(); it != previous.rend(); ++it) {
      rex::cvar::SetFlagByName(it->first, it->second);
    }
  }
  void Key(uint16_t key, bool down, bool repeat = false) {
    rex::ui::KeyEvent event(nullptr, VirtualKey(key), 1, repeat, false, false, false, false);
    if (down) {
      driver.OnKeyDown(event);
    } else {
      driver.OnKeyUp(event);
    }
  }
  rex::input::X_INPUT_STATE State() {
    rex::input::X_INPUT_STATE state{};
    REQUIRE(driver.GetDeviceState(id, &state) == X_ERROR_SUCCESS);
    return state;
  }
  void Lose() {
    rex::ui::UISetupEvent event(nullptr);
    driver.OnLostFocus(event);
  }
  void Regain(const bool (&physical)[256]) {
    for (size_t key = 0; key < 256; ++key) {
      held[key] = physical[key];
    }
    rex::ui::UISetupEvent event(nullptr);
    driver.OnGotFocus(event);
    driver.SynchronizeFocusedKeyboard(physical);
  }
  void RequireNoKeystroke() {
    rex::input::X_INPUT_KEYSTROKE keystroke{};
    CHECK(driver.GetDeviceKeystroke(id, 0, &keystroke) == X_ERROR_EMPTY);
  }
};

}  // namespace

TEST_CASE("A movement key held across a focus loss moves on after it", "[input][mnk][focus]") {
  DriverFixture f;
  f.Key('W', true);
  CHECK(f.State().gamepad.thumb_ly > 0);
  f.Key('W', false);  // SDL_ResetKeyboard sends it before FOCUS_LOST.
  f.Lose();
  CHECK(f.State().gamepad.thumb_ly == 0);
  bool physical[256] = {};
  physical['W'] = true;
  f.Regain(physical);
  CHECK(f.State().gamepad.thumb_ly > 0);
  f.Key('W', false);
  CHECK(f.State().gamepad.thumb_ly == 0);
}

TEST_CASE("Keys held across a focus loss press no button and send no keystroke",
          "[input][mnk][focus]") {
  DriverFixture f;
  // Drain the keystrokes of the binds set up.
  rex::input::X_INPUT_KEYSTROKE drained{};
  while (f.driver.GetDeviceKeystroke(f.id, 0, &drained) != X_ERROR_EMPTY) {
  }
  bool physical[256] = {};
  for (uint16_t key : std::initializer_list<uint16_t>{'W', 'E', 'R', 'Q', 0x09, 0x1B, 0x20, 0x01,
                                                      0x02, 0x04, 0x05, 0x06, 0x0E, 0x0F}) {
    physical[key] = true;
  }
  f.Lose();
  f.Regain(physical);
  auto state = f.State();
  CHECK(state.gamepad.thumb_ly > 0);
  CHECK(state.gamepad.buttons == 0);
  CHECK(state.gamepad.left_trigger == 0);
  CHECK(state.gamepad.right_trigger == 0);
  f.RequireNoKeystroke();
  // The key repeat (SDL sends it as a press) does not get past either.
  f.Key(0x09, true, true);
  f.Key('E', true, true);
  CHECK(f.State().gamepad.buttons == 0);
  f.RequireNoKeystroke();
  // Released and pressed again: a real press.
  f.Key('E', false);
  f.Key('E', true);
  CHECK(f.State().gamepad.buttons == rex::input::X_INPUT_GAMEPAD_A);
}

TEST_CASE("Released keys stay up and an inactive driver keeps the pad neutral",
          "[input][mnk][focus]") {
  DriverFixture f;
  f.Key('W', true);
  (void)f.State();
  f.Lose();
  bool physical[256] = {};
  f.Regain(physical);
  CHECK(f.State().gamepad.thumb_ly == 0);
  physical['W'] = true;
  f.Regain(physical);
  f.driver.set_is_active_callback([] { return false; });
  CHECK(f.State().gamepad.thumb_ly == 0);
  f.driver.set_is_active_callback([] { return true; });
  CHECK(f.State().gamepad.thumb_ly > 0);
}

TEST_CASE("A recovered generic modifier is released by its key event", "[input][mnk][focus]") {
  DriverFixture f;
  f.Set("keybind_lstick_up", "Shift+W");
  bool physical[256] = {};
  physical['W'] = physical[uint16_t(VirtualKey::kShift)] = true;
  f.Lose();
  f.Regain(physical);
  CHECK(f.State().gamepad.thumb_ly > 0);
  f.Key(uint16_t(VirtualKey::kShift), false);
  CHECK(f.State().gamepad.thumb_ly == 0);
  f.Key(uint16_t(VirtualKey::kShift), true);
  CHECK(f.State().gamepad.thumb_ly > 0);
}

TEST_CASE("A recovered key let go without a key-up is released by the keyboard's state",
          "[input][mnk][focus]") {
  DriverFixture f;
  f.Set("keybind_lstick_left", "A");
  f.Set("keybind_lstick_right", "D");
  bool physical[256] = {};
  physical['W'] = physical['D'] = true;
  f.Lose();
  f.Regain(physical);
  auto state = f.State();
  CHECK(state.gamepad.thumb_ly > 0);
  CHECK(state.gamepad.thumb_lx > 0);
  // SDL holds W as up since the loss: it drops W's key-up.
  f.held['W'] = false;
  state = f.State();
  CHECK(state.gamepad.thumb_ly == 0);
  CHECK(state.gamepad.thumb_lx > 0);
  f.RequireNoKeystroke();
  // A new press of W is a real one.
  f.held['W'] = true;
  f.Key('W', true);
  CHECK(f.State().gamepad.thumb_ly > 0);
}
