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

}  // namespace rex::graphics::native
