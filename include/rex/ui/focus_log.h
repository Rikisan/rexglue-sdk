/**
 * @file        ui/focus_log.h
 * @brief       What the window's focus log may say about another process
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string_view>

namespace rex::ui {

// The file name of a process's image path (WindowSDL's focus loss log names
// the program that took the focus): never its folders, which may hold the
// user's name, and never a window title. "unknown" without one.
constexpr std::string_view ExecutableFileName(std::string_view image_path) {
  const std::string_view::size_type separator = image_path.find_last_of("\\/");
  if (separator != std::string_view::npos) {
    image_path.remove_prefix(separator + 1);
  }
  return image_path.empty() ? std::string_view("unknown") : image_path;
}

}  // namespace rex::ui
