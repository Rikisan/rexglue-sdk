#pragma once
/**
 * @file        rex/ui/display_aspect.h
 * @brief       The aspect ratio a title is asked to draw for, and the one it says it draws for
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cmath>
#include <cstdint>
#include <string_view>

// Wider (or narrower) pictures than the console's 16:9 are the title's work: its camera, culling,
// HUD and movies. The SDK gives it one answer to "what shape should I draw for" (display_aspect,
// GetRequest) and shows what it then draws at that shape (SetTitleFrameAspect), with the same
// fitting (present_letterbox) as before. The video mode the game is told (VdQueryVideoMode) and
// the size of the guest's render targets do not change, so the native renderer's temporal upscalers
// and frame generation get the same images as without it: their output rectangle is the
// presenter's, and their aspect comes from the title's matrices.
//
// A title that supports it, once a frame (its present hook, for example):
//
//   const auto request = rex::ui::display_aspect::GetRequest();
//   if (request.generation != applied_generation_) {
//     applied_generation_ = request.generation;
//     Ratio aspect = request.ratio.valid() ? Clamp(request.ratio, {16, 9}, {32, 9}) : Ratio{};
//     PatchCamera(aspect.valid() ? aspect.value() : 16.0 / 9.0);  // the title's own work
//     SetTitleFrameAspect(aspect);                                // 0:0 = back to the video mode
//   }
//
// All functions are thread-safe. The values live in rexruntime, shared with the GPU plugins.

namespace rex::ui::display_aspect {

// A width:height ratio in lowest terms. 0:0 is none.
struct Ratio {
  uint32_t x = 0;
  uint32_t y = 0;
  constexpr bool valid() const { return x != 0 && y != 0; }
  constexpr double value() const { return valid() ? double(x) / double(y) : 0.0; }
  friend constexpr bool operator==(const Ratio&, const Ratio&) = default;
};

// Terms of a Ratio stay at or below this (larger ones are approximated), so a presenter can
// multiply them by a surface size in 64 bits.
constexpr uint32_t kMaxTerm = 1u << 20;

// x:y in lowest terms, 0:0 if either is 0.
Ratio MakeRatio(uint64_t x, uint64_t y);
// The ratio of a computed value (denominator up to 10000), 0:0 for one that is not positive.
Ratio RatioFromValue(double value);
// "16:9", "21:9", "3440x1440", "64/27" or a number such as "2.39" (0.25 to 10). false for anything
// else, including "original" and "auto".
bool ParseRatio(std::string_view text, Ratio& out);
// `ratio` limited to [min, max] (by value); an invalid ratio stays invalid, an invalid bound is
// none.
Ratio Clamp(Ratio ratio, Ratio min, Ratio max);

enum class Mode : uint8_t {
  kOriginal,  // display_aspect = "original" (default): the title keeps its own
  kAuto,      // "auto": the picture's shape (see Request::ratio)
  kFixed,     // a ratio
};

struct Request {
  Mode mode = Mode::kOriginal;
  // kFixed: the configured ratio. kOriginal: 0:0. kAuto: in borderless fullscreen with
  // `resolution` set, that size's shape (the desktop keeps its own mode, the picture is fitted into
  // it with bars); otherwise the output surface's shape (the window; the display mode in exclusive
  // fullscreen). Before the presenter has connected, `resolution`'s shape, or 0:0 without one.
  Ratio ratio;
  // Changes whenever the request may have: display_aspect or resolution changed, the output
  // changed shape, or the window entered or left borderless fullscreen.
  // Never 0, so a title starting from 0 applies the first request.
  uint32_t generation = 0;
};

// What display_aspect asks for, resolved.
Request GetRequest();
// Request::generation alone, for a cheap check each frame.
uint32_t GetGeneration();

// The output surface's size in pixels as the presenter last connected to it (0 x 0 before), and
// whether the window was in borderless (not exclusive) fullscreen then. SetOutputSize is the
// presenter's; a minimized window keeps the last size.
void SetOutputSize(uint32_t width, uint32_t height, bool borderless_fullscreen = false);
void GetOutputSize(uint32_t& width, uint32_t& height);

// The shape the title's frames are drawn for (its projection). While valid, every presenter shows
// the guest picture at this shape instead of the video mode's, fitted to the window by
// present_letterbox as usual: the same 16:9 image drawn with a 21:9 camera, shown 21:9 wide.
// 0:0 returns to the shape the game was told: 16:9 for a widescreen video mode (whatever its exact
// size, as the console's are), else the mode's own. Takes effect from the next guest frame.
void SetTitleFrameAspect(Ratio ratio);
Ratio GetTitleFrameAspect();

// Hor+ (the vertical field of view kept, more shown at the sides): a perspective projection's
// horizontal scale (1 / tan of the horizontal half-angle, element [0][0]) made for `from_aspect`,
// re-made for `to_aspect`.
inline float HorPlusScaleX(float scale_x, double from_aspect, double to_aspect) {
  if (!(from_aspect > 0.0) || !(to_aspect > 0.0)) {
    return scale_x;
  }
  return float(double(scale_x) * from_aspect / to_aspect);
}
// The same for a horizontal field of view in radians.
inline float HorPlusFovX(float fov_x, double from_aspect, double to_aspect) {
  if (!(from_aspect > 0.0) || !(to_aspect > 0.0)) {
    return fov_x;
  }
  return float(2.0 * std::atan(std::tan(double(fov_x) * 0.5) * to_aspect / from_aspect));
}

struct Region {
  float x = 0.0f;
  float y = 0.0f;
  float width = 0.0f;
  float height = 0.0f;
};
// The centred part of a width x height area no wider than `max_aspect` (all of it when the area is
// not wider, or `max_aspect` is invalid): where a HUD made for 16:9 belongs on a wider screen.
Region CenteredRegion(float width, float height, Ratio max_aspect);
// CenteredRegion by ui_overlay_max_aspect: where the SDK's corner overlays (achievement toasts) go.
Region OverlayRegion(float width, float height);

}  // namespace rex::ui::display_aspect
