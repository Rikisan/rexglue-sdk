/**
 * @file        ui/sdl_fullscreen_mode.h
 * @brief       Conservative equality for an already-fullscreen SDL window
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#pragma once

#include <SDL3/SDL_video.h>

namespace rex::ui::detail {

inline bool FullscreenModeUnchanged(bool fullscreen, bool requested_fullscreen,
                                    const SDL_DisplayMode* current,
                                    const SDL_DisplayMode* requested) {
  if (!fullscreen || !requested_fullscreen)
    return false;
  // Null denotes borderless desktop fullscreen.
  if (!current || !requested)
    return current == requested;
  return current->displayID == requested->displayID && current->format == requested->format &&
         current->w == requested->w && current->h == requested->h &&
         current->pixel_density == requested->pixel_density &&
         current->refresh_rate == requested->refresh_rate &&
         current->refresh_rate_numerator == requested->refresh_rate_numerator &&
         current->refresh_rate_denominator == requested->refresh_rate_denominator &&
         current->internal == requested->internal;
}

}  // namespace rex::ui::detail
