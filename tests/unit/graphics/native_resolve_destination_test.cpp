/**
 * @file        graphics/native_resolve_destination_test.cpp
 * @brief       Native renderer: fixed16 resolves into float16 textures, deferred
 *              writes from scaled resolve images, a texture covered by one resolve
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/native/deferred_texture.h>
#include <rex/graphics/native/resolve_destination.h>
#include <rex/graphics/native/scale.h>

using namespace rex::graphics;
using namespace rex::graphics::native;
using ColorRtFormat = xenos::ColorRenderTargetFormat;

TEST_CASE("Fixed16 resolves into float16 of as many components only",
          "[graphics][native][resolve]") {
  CHECK(Fixed16ResolveFloat16Format(ColorRtFormat::k_16_16_16_16,
                                    xenos::ColorFormat::k_16_16_16_16_FLOAT, false, false) ==
        ColorRtFormat::k_16_16_16_16_FLOAT);
  CHECK(Fixed16ResolveFloat16Format(ColorRtFormat::k_16_16, xenos::ColorFormat::k_16_16_FLOAT,
                                    false, false) == ColorRtFormat::k_16_16_FLOAT);
  // Other component counts, formats, an exponent bias or a swap: the target's
  // own conversion.
  CHECK_FALSE(Fixed16ResolveFloat16Format(ColorRtFormat::k_16_16_16_16,
                                          xenos::ColorFormat::k_16_16_FLOAT, false, false));
  CHECK_FALSE(Fixed16ResolveFloat16Format(ColorRtFormat::k_16_16,
                                          xenos::ColorFormat::k_16_16_16_16_FLOAT, false, false));
  CHECK_FALSE(Fixed16ResolveFloat16Format(ColorRtFormat::k_16_16_16_16,
                                          xenos::ColorFormat::k_16_16_16_16, false, false));
  CHECK_FALSE(Fixed16ResolveFloat16Format(ColorRtFormat::k_16_16_16_16_FLOAT,
                                          xenos::ColorFormat::k_16_16_16_16_FLOAT, false, false));
  CHECK_FALSE(Fixed16ResolveFloat16Format(ColorRtFormat::k_8_8_8_8,
                                          xenos::ColorFormat::k_16_16_16_16_FLOAT, false, false));
  CHECK_FALSE(Fixed16ResolveFloat16Format(ColorRtFormat::k_16_16_16_16,
                                          xenos::ColorFormat::k_16_16_16_16_FLOAT, true, false));
  CHECK_FALSE(Fixed16ResolveFloat16Format(ColorRtFormat::k_16_16_16_16,
                                          xenos::ColorFormat::k_16_16_16_16_FLOAT, false, true));
}

TEST_CASE("The float16 EDRAM format replaces bits 26-29 only", "[graphics][native][resolve]") {
  const uint32_t fixed16_info = 0x12345678u;
  const uint32_t rest = fixed16_info & ~(uint32_t(15) << 26);
  const uint32_t rgba =
      WithResolveEdramFormat(fixed16_info, ColorRtFormat::k_16_16_16_16_FLOAT);
  CHECK((rgba & ~(uint32_t(15) << 26)) == rest);
  CHECK(((rgba >> 26) & 15) == uint32_t(ColorRtFormat::k_16_16_16_16_FLOAT));
  const uint32_t rg = WithResolveEdramFormat(UINT32_MAX, ColorRtFormat::k_16_16_FLOAT);
  CHECK((rg | (uint32_t(15) << 26)) == UINT32_MAX);
  CHECK(((rg >> 26) & 15) == uint32_t(ColorRtFormat::k_16_16_FLOAT));
}

TEST_CASE("A deferred write from a scaled resolve image needs the scaled size",
          "[graphics][native][resolve]") {
  // 1280x720 at 2x and 3x: a whole image, and one a pixel short.
  CHECK(DeferredWriteFitsImage(1280, 720, false, false, 2560, 1440, 8));
  CHECK_FALSE(DeferredWriteFitsImage(1280, 720, false, false, 2559, 1440, 8));
  CHECK_FALSE(DeferredWriteFitsImage(1280, 720, false, false, 2560, 1439, 8));
  CHECK(DeferredWriteFitsImage(1280, 720, false, false, 3840, 2160, 12));
  CHECK_FALSE(DeferredWriteFitsImage(1280, 720, false, false, 2560, 1440, 12));
  // A fractional scale rounds the host size up.
  CHECK(DeferredWriteFitsImage(1281, 721, false, false, ScaleSize(1281, 6), ScaleSize(721, 6), 6));
  CHECK_FALSE(DeferredWriteFitsImage(1281, 721, false, false, ScaleSize(1281, 6) - 1,
                                     ScaleSize(721, 6), 6));
  // Converting writes only at 1x, never depth, never empty.
  CHECK_FALSE(DeferredWriteFitsImage(1280, 720, true, false, 2560, 1440, 8));
  CHECK(DeferredWriteFitsImage(1280, 720, true, false, 1280, 720, kScale4Min));
  CHECK_FALSE(DeferredWriteFitsImage(1280, 720, false, true, 2560, 1440, 8));
  CHECK_FALSE(DeferredWriteFitsImage(0, 720, false, false, 2560, 1440, 8));
}

// native_scaled_newest_resolve_covers relies on this: the newest resolve
// covers a texture alone (Perfect Dark Zero: a 1344x1344 shadow map).
TEST_CASE("One resolve covers a texture at 1.5x, 2x and 3x", "[graphics][native][resolve]") {
  const Rect whole{0, 0, 1344, 1344};
  for (uint32_t scale4 : {6u, 8u, 12u}) {
    const uint32_t host = ScaleSize(1344, scale4);
    CHECK(DeferredSingleResolveCovers(whole, whole, 1344, 1344, host, host, scale4));
    // A host image a pixel short, a source offset, a destination elsewhere or
    // a smaller source: the base is still needed.
    CHECK_FALSE(DeferredSingleResolveCovers(whole, whole, 1344, 1344, host - 1, host, scale4));
    CHECK_FALSE(DeferredSingleResolveCovers({8, 0, 1352, 1344}, whole, 1344, 1344, host, host,
                                            scale4));
    CHECK_FALSE(DeferredSingleResolveCovers(whole, {8, 0, 1352, 1344}, 1344, 1344, host, host,
                                            scale4));
    CHECK_FALSE(DeferredSingleResolveCovers({0, 0, 1336, 1344}, {0, 0, 1336, 1344}, 1344, 1344,
                                            host, host, scale4));
  }
  CHECK(ScaleSize(1344, 8) == 2688);
  CHECK(ScaleSize(1344, 12) == 4032);
  // At 1x there is nothing to cover; at 1.5x an odd edge leaves a host column.
  CHECK_FALSE(DeferredSingleResolveCovers(whole, whole, 1344, 1344, 1344, 1344, kScale4Min));
  const Rect odd{0, 0, 1281, 720};
  CHECK_FALSE(DeferredSingleResolveCovers(odd, odd, 1281, 720, ScaleSize(1281, 6),
                                          ScaleSize(720, 6), 6));
}
