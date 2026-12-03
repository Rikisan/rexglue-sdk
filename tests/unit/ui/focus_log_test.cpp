/**
 * @file        ui/focus_log_test.cpp
 * @brief       Tests for what the focus log says about another process
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/ui/focus_log.h>

using rex::ui::ExecutableFileName;

TEST_CASE("The focus log names a program by its file name only", "[ui][focus]") {
  static_assert(ExecutableFileName("C:\\Users\\someone\\AppData\\Local\\Discord\\Discord.exe") ==
                "Discord.exe");
  CHECK(ExecutableFileName("C:/Program Files/Steam/steam.exe") == "steam.exe");
  CHECK(ExecutableFileName("/usr/bin/gnome-shell") == "gnome-shell");
  CHECK(ExecutableFileName("explorer.exe") == "explorer.exe");
}

TEST_CASE("The focus log says unknown without a file name", "[ui][focus]") {
  CHECK(ExecutableFileName("") == "unknown");
  CHECK(ExecutableFileName("C:\\Windows\\") == "unknown");
}
