/**
 * @file        graphics/native/resolve_destination.h
 * @brief       Native renderer: a resolve's destination as its texture sees it
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <optional>

#include <rex/graphics/native/scale.h>
#include <rex/graphics/xenos.h>

namespace rex::graphics::native {

// Exact destination layout and rectangle, not its conservative tiled byte
// bounds. Equal byte bounds alone do not prove that a later resolve overwrites
// every texel (8x8 and 32x32 can have the same bounds).
struct ResolveWriteCoverage {
  uint32_t base = 0;
  uint32_t pitch_and_offset = 0;
  uint32_t width_div_8 = 0;
  uint32_t height_div_8 = 0;
  uint32_t dest_info = 0;
  bool operator==(const ResolveWriteCoverage&) const = default;
};

// A resolve at 1x whose rectangle starts at the destination's origin,
// described by its guest memory layout: a texture made for it exists when one
// with the key a fetch constant gives (2D, one level, tiled) is of the
// resolve's size or up to 7 texels narrower or shorter (a resolve covers
// whole 8x8 blocks). Its own header: the resolver keeps these without the
// texture cache's (whose SPIR-V includes must not come before others').
struct ResolveDestination {
  // Physical, 4 KB aligned.
  uint32_t base = 0;
  // Aligned to 32 texels.
  uint32_t pitch_texels = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  xenos::TextureFormat format = xenos::TextureFormat::k_8_8_8_8;
  xenos::Endian endianness = xenos::Endian::kNone;
};

// native_resolve_fixed16_into_textures: a 16-bit fixed target's converting
// resolve into float16 of as many components, without exponent bias or swap,
// gives the float16 EDRAM format whose plain write stores the same memory
// (packHalf2x16 of the converted values); kNone for anything else.
constexpr std::optional<xenos::ColorRenderTargetFormat> Fixed16ResolveFloat16Format(
    xenos::ColorRenderTargetFormat source, xenos::ColorFormat dest, bool exp_bias, bool swap) {
  using ColorRtFormat = xenos::ColorRenderTargetFormat;
  if (exp_bias || swap) {
    return std::nullopt;
  }
  if (source == ColorRtFormat::k_16_16_16_16 && dest == xenos::ColorFormat::k_16_16_16_16_FLOAT) {
    return ColorRtFormat::k_16_16_16_16_FLOAT;
  }
  if (source == ColorRtFormat::k_16_16 && dest == xenos::ColorFormat::k_16_16_FLOAT) {
    return ColorRtFormat::k_16_16_FLOAT;
  }
  return std::nullopt;
}

// The resolve memory write's EDRAM info constant with another EDRAM format
// (bits 26-29), the rest kept.
constexpr uint32_t WithResolveEdramFormat(uint32_t edram_info,
                                          xenos::ColorRenderTargetFormat format) {
  return (edram_info & ~(uint32_t(15) << 26)) | ((uint32_t(format) & 15) << 26);
}

// native_resolve_memory_lazy_scaled: a deferred memory write done later from
// a resolve image at scale4 (raw, not converting, colour) needs the image's
// host size to hold the write's guest rectangle scaled.
constexpr bool DeferredWriteFitsImage(uint32_t width, uint32_t height, bool converting, bool depth,
                                      uint32_t image_width, uint32_t image_height,
                                      uint32_t scale4) {
  return !depth && (scale4 == kScale4Min || !converting) && width && height &&
         image_width >= ScaleSize(width, scale4) && image_height >= ScaleSize(height, scale4);
}

}  // namespace rex::graphics::native
