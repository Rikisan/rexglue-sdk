/**
 * @file        ui/display_aspect.cpp
 * @brief       display_aspect and ui_overlay_max_aspect, resolved for titles and presenters
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/ui/display_aspect.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <mutex>
#include <numeric>
#include <string>

#include <rex/cvar.h>
#include <rex/graphics/video_mode_util.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/string/numeric.h>
#include <rex/ui/flags.h>

REXCVAR_DEFINE_STRING(display_aspect, "original", "Display",
                      "Aspect ratio the game is asked to draw for, in games that support it: "
                      "original (the game's own), auto (the shape of resolution in borderless "
                      "fullscreen, else of the window or display mode), or a ratio such as 21:9, "
                      "32:9, 3440x1440 or 2.39. The video mode the game is told does not change; "
                      "other games ignore it");

REXCVAR_DEFINE_STRING(ui_overlay_max_aspect, "16:9", "UI",
                      "Overlays placed at a screen corner (achievement toasts) stay within the "
                      "centred part of the screen of at most this aspect ratio, such as 16:9; "
                      "empty or 0 uses the whole width");

namespace rex::ui::display_aspect {

namespace {

constexpr uint64_t Pack(uint32_t a, uint32_t b) {
  return (uint64_t(a) << 32) | b;
}
constexpr uint32_t High(uint64_t v) {
  return uint32_t(v >> 32);
}
constexpr uint32_t Low(uint64_t v) {
  return uint32_t(v);
}

struct Config {
  Mode mode = Mode::kOriginal;
  Ratio fixed;
  Ratio resolution;  // the shape of `resolution` when it names a size
  Ratio overlay_max = {16, 9};
};

std::once_flag init_once;
std::mutex config_mutex;
Config config;
std::atomic<uint32_t> generation{1};
std::atomic<uint64_t> output_size{0};
std::atomic<bool> output_borderless_fullscreen{false};
std::atomic<uint64_t> title_frame_aspect{0};

std::string Normalized(std::string_view text) {
  std::string normalized;
  normalized.reserve(text.size());
  for (char c : text) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (!std::isspace(u)) {
      normalized.push_back(char(std::tolower(u)));
    }
  }
  return normalized;
}

bool ParseUnsigned(std::string_view text, uint64_t& out) {
  if (text.empty()) {
    return false;
  }
  auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
  return error == std::errc() && end == text.data() + text.size() && out > 0;
}

void ApplyDisplayAspect(std::string_view value) {
  const std::string text = Normalized(value);
  Config& c = config;
  if (text.empty() || text == "original") {
    c.mode = Mode::kOriginal;
    c.fixed = {};
  } else if (text == "auto") {
    c.mode = Mode::kAuto;
    c.fixed = {};
  } else if (Ratio ratio; ParseRatio(text, ratio)) {
    c.mode = Mode::kFixed;
    c.fixed = ratio;
  } else {
    REXLOG_WARN("display_aspect = \"{}\" is not original, auto or a ratio such as 21:9: original",
                value);
    c.mode = Mode::kOriginal;
    c.fixed = {};
  }
  if (c.mode == Mode::kFixed) {
    REXLOG_INFO("display_aspect: {}:{} ({:.4f}) for games that support it", c.fixed.x, c.fixed.y,
                c.fixed.value());
  } else if (c.mode == Mode::kAuto) {
    REXLOG_INFO("display_aspect: auto (the picture's shape) for games that support it");
  }
}

void ApplyResolution(std::string_view value) {
  int32_t width = 0, height = 0;
  config.resolution =
      rex::graphics::video_mode_util::TryParseResolutionPreset(value, width, height) && width > 0 &&
              height > 0
          ? MakeRatio(uint64_t(width), uint64_t(height))
          : Ratio{};
}

void ApplyOverlayMaxAspect(std::string_view value) {
  const std::string text = Normalized(value);
  Ratio ratio;
  if (text.empty() || text == "0" || text == "off" || text == "none") {
    ratio = {};
  } else if (!ParseRatio(text, ratio)) {
    REXLOG_WARN("ui_overlay_max_aspect = \"{}\" is not a ratio such as 16:9: the whole width",
                value);
    ratio = {};
  }
  config.overlay_max = ratio;
}

void EnsureInit() {
  std::call_once(init_once, [] {
    // Registered first: a change while reading below then only applies twice.
    rex::cvar::RegisterChangeCallback("display_aspect", [](std::string_view, std::string_view v) {
      {
        std::lock_guard<std::mutex> lock(config_mutex);
        ApplyDisplayAspect(v);
      }
      generation.fetch_add(1, std::memory_order_acq_rel);
    });
    rex::cvar::RegisterChangeCallback("resolution", [](std::string_view, std::string_view v) {
      {
        std::lock_guard<std::mutex> lock(config_mutex);
        ApplyResolution(v);
      }
      generation.fetch_add(1, std::memory_order_acq_rel);
    });
    rex::cvar::RegisterChangeCallback("ui_overlay_max_aspect",
                                      [](std::string_view, std::string_view v) {
                                        std::lock_guard<std::mutex> lock(config_mutex);
                                        ApplyOverlayMaxAspect(v);
                                      });
    const std::string display_value = REXCVAR_GET(display_aspect);
    const std::string overlay_value = REXCVAR_GET(ui_overlay_max_aspect);
    const std::string resolution_value = REXCVAR_GET(resolution);
    std::lock_guard<std::mutex> lock(config_mutex);
    ApplyDisplayAspect(display_value);
    ApplyResolution(resolution_value);
    ApplyOverlayMaxAspect(overlay_value);
  });
}

}  // namespace

Ratio MakeRatio(uint64_t x, uint64_t y) {
  if (!x || !y) {
    return {};
  }
  const uint64_t divisor = std::gcd(x, y);
  x /= divisor;
  y /= divisor;
  if (x > kMaxTerm || y > kMaxTerm) {
    return RatioFromValue(double(x) / double(y));
  }
  return {uint32_t(x), uint32_t(y)};
}

Ratio RatioFromValue(double value) {
  if (!(value > 0.0) || !std::isfinite(value)) {
    return {};
  }
  constexpr double kDenominator = 10000.0;
  const double numerator = std::round(value * kDenominator);
  if (numerator < 1.0 || numerator > double(kMaxTerm) * kDenominator) {
    return {};
  }
  uint64_t x = uint64_t(numerator), y = uint64_t(kDenominator);
  const uint64_t divisor = std::gcd(x, y);
  x /= divisor;
  y /= divisor;
  if (x > kMaxTerm) {
    // Only a value above kMaxTerm / 10000 per unit gets here: drop precision.
    const uint64_t shrink = (x + kMaxTerm - 1) / kMaxTerm;
    x /= shrink;
    y = std::max<uint64_t>(y / shrink, 1);
  }
  return {uint32_t(x), uint32_t(y)};
}

bool ParseRatio(std::string_view text_in, Ratio& out) {
  const std::string text = Normalized(text_in);
  const size_t separator = text.find_first_of(":x/");
  if (separator != std::string::npos) {
    uint64_t x = 0, y = 0;
    if (!ParseUnsigned(std::string_view(text).substr(0, separator), x) ||
        !ParseUnsigned(std::string_view(text).substr(separator + 1), y) || x > 100000 ||
        y > 100000) {
      return false;
    }
    const Ratio ratio = MakeRatio(x, y);
    if (!ratio.valid() || ratio.value() < 0.25 || ratio.value() > 10.0) {
      return false;
    }
    out = ratio;
    return true;
  }
  if (text.empty()) {
    return false;
  }
  double value = 0.0;
#if REX_PLATFORM_MAC
  auto [end, error] =
      rex::string::detail::portable_float_from_chars(text.data(), text.data() + text.size(), value);
#else
  auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
#endif
  if (error != std::errc() || end != text.data() + text.size() || !(value >= 0.25) ||
      !(value <= 10.0)) {
    return false;
  }
  const Ratio ratio = RatioFromValue(value);
  if (!ratio.valid()) {
    return false;
  }
  out = ratio;
  return true;
}

Ratio Clamp(Ratio ratio, Ratio min, Ratio max) {
  if (!ratio.valid()) {
    return ratio;
  }
  // a < b for a.x / a.y < b.x / b.y, exactly.
  auto less = [](Ratio a, Ratio b) { return uint64_t(a.x) * b.y < uint64_t(b.x) * a.y; };
  if (min.valid() && less(ratio, min)) {
    ratio = min;
  }
  if (max.valid() && less(max, ratio)) {
    ratio = max;
  }
  return ratio;
}

Request GetRequest() {
  EnsureInit();
  Request request;
  // The generation first: a change after it is seen as a new generation next time.
  request.generation = generation.load(std::memory_order_acquire);
  Config c;
  {
    std::lock_guard<std::mutex> lock(config_mutex);
    c = config;
  }
  request.mode = c.mode;
  switch (c.mode) {
    case Mode::kFixed:
      request.ratio = c.fixed;
      break;
    case Mode::kAuto: {
      const uint64_t size = output_size.load(std::memory_order_acquire);
      // Borderless fullscreen keeps the desktop's mode whatever `resolution` says: a size chosen
      // there is the picture's shape, fitted into the display with bars. Elsewhere the surface is
      // that size already (the window, the exclusive mode) and follows a resized window.
      if (c.resolution.valid() &&
          (!size || output_borderless_fullscreen.load(std::memory_order_acquire))) {
        request.ratio = c.resolution;
      } else {
        request.ratio = MakeRatio(High(size), Low(size));
      }
      break;
    }
    case Mode::kOriginal:
      break;
  }
  return request;
}

uint32_t GetGeneration() {
  EnsureInit();
  return generation.load(std::memory_order_acquire);
}

void SetOutputSize(uint32_t width, uint32_t height, bool borderless_fullscreen) {
  if (!width || !height) {
    return;
  }
  const bool previous_borderless =
      output_borderless_fullscreen.exchange(borderless_fullscreen, std::memory_order_acq_rel);
  const uint64_t size = Pack(width, height);
  const uint64_t previous = output_size.exchange(size, std::memory_order_acq_rel);
  // Only a change of shape, or of whether `resolution` decides it, can change an auto request.
  if (previous_borderless != borderless_fullscreen ||
      MakeRatio(High(previous), Low(previous)) != MakeRatio(width, height)) {
    generation.fetch_add(1, std::memory_order_acq_rel);
  }
}

void GetOutputSize(uint32_t& width, uint32_t& height) {
  const uint64_t size = output_size.load(std::memory_order_acquire);
  width = High(size);
  height = Low(size);
}

void SetTitleFrameAspect(Ratio ratio) {
  if (!ratio.valid()) {
    ratio = {};
  } else {
    ratio = MakeRatio(ratio.x, ratio.y);
  }
  const uint64_t packed = Pack(ratio.x, ratio.y);
  if (title_frame_aspect.exchange(packed, std::memory_order_acq_rel) == packed) {
    return;
  }
  if (ratio.valid()) {
    REXLOG_INFO("Title frames drawn for {}:{} ({:.4f}): shown at that shape", ratio.x, ratio.y,
                ratio.value());
  } else {
    REXLOG_INFO("Title frames drawn for the video mode's shape again");
  }
}

Ratio GetTitleFrameAspect() {
  const uint64_t packed = title_frame_aspect.load(std::memory_order_acquire);
  return {High(packed), Low(packed)};
}

Region CenteredRegion(float width, float height, Ratio max_aspect) {
  Region region{0.0f, 0.0f, width, height};
  if (!max_aspect.valid() || !(width > 0.0f) || !(height > 0.0f)) {
    return region;
  }
  const float max_width = height * float(max_aspect.x) / float(max_aspect.y);
  if (width > max_width) {
    region.width = max_width;
    region.x = std::floor((width - max_width) * 0.5f);
  }
  return region;
}

Region OverlayRegion(float width, float height) {
  EnsureInit();
  Ratio max_aspect;
  {
    std::lock_guard<std::mutex> lock(config_mutex);
    max_aspect = config.overlay_max;
  }
  return CenteredRegion(width, height, max_aspect);
}

}  // namespace rex::ui::display_aspect
