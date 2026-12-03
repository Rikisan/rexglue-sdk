/**
 * @file        graphics/object_motion_policy_test.cpp
 * @brief       Tests for which draws object motion keeps and how it matches them
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <cstdint>

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/native/object_motion_policy.h>

using namespace rex::graphics::native;

TEST_CASE("A narrow viewport depth range is a depth band", "[graphics][native][motion]") {
  // A view model squeezed in front of the scene, either depth direction.
  CHECK(IsObjectMotionDepthBand(0.0f, 0.005f));
  CHECK(IsObjectMotionDepthBand(0.005f, 0.0f));
  CHECK(IsObjectMotionDepthBand(0.3f, 0.3f));
  // The scene itself.
  CHECK_FALSE(IsObjectMotionDepthBand(0.0f, 1.0f));
  CHECK_FALSE(IsObjectMotionDepthBand(1.0f, 0.0f));
  CHECK_FALSE(IsObjectMotionDepthBand(0.0f, kObjectMotionDepthBandMaxRange));
}

TEST_CASE("Shader depth is kept only in a depth band", "[graphics][native][motion]") {
  CHECK(IsObjectMotionCapturable(false, false));
  CHECK(IsObjectMotionCapturable(true, false));
  CHECK(IsObjectMotionCapturable(true, true));
  CHECK_FALSE(IsObjectMotionCapturable(false, true));
}

TEST_CASE("Only a depth band draw with shader depth is matched by its band",
          "[graphics][native][motion]") {
  CHECK(GetObjectMotionMatch(true, true) == ObjectMotionMatch::kDepthBand);
  // Its interpolated depth is the stored one: the stricter test keeps
  // overlapping view model parts apart.
  CHECK(GetObjectMotionMatch(true, false) == ObjectMotionMatch::kExactDepth);
  CHECK(GetObjectMotionMatch(false, false) == ObjectMotionMatch::kExactDepth);
  CHECK(GetObjectMotionMatch(false, true) == ObjectMotionMatch::kExactDepth);
}

TEST_CASE("The exact test needs the draw's own depth at the pixel", "[graphics][native][motion]") {
  const auto exact = ObjectMotionMatch::kExactDepth;
  CHECK(IsObjectMotionVisibleSurface(exact, 0.5f, 0.5f, 0.0f, 1.0f));
  CHECK(IsObjectMotionVisibleSurface(exact, 0.50002f, 0.5f, 0.0f, 1.0f));
  // Behind something else.
  CHECK_FALSE(IsObjectMotionVisibleSurface(exact, 0.6f, 0.5f, 0.0f, 1.0f));
  // In a band the depths are close together; still told apart.
  CHECK_FALSE(IsObjectMotionVisibleSurface(exact, 0.004f, 0.003f, 0.0f, 0.005f));
}

TEST_CASE("The band test takes any stored depth inside the band", "[graphics][native][motion]") {
  const auto band = ObjectMotionMatch::kDepthBand;
  // The pixel shader wrote another depth than the interpolated one.
  CHECK(IsObjectMotionVisibleSurface(band, 0.004f, 0.001f, 0.0f, 0.005f));
  CHECK(IsObjectMotionVisibleSurface(band, 0.004f, 0.001f, 0.005f, 0.0f));
  CHECK(IsObjectMotionVisibleSurface(band, 0.0f, 0.00505f, 0.0f, 0.005f));
  // The scene behind the view model.
  CHECK_FALSE(IsObjectMotionVisibleSurface(band, 0.004f, 0.7f, 0.0f, 0.005f));
  CHECK_FALSE(IsObjectMotionVisibleSurface(band, 0.004f, 0.006f, 0.0f, 0.005f));
}

namespace {
ObjectMotionDrawIdentity ViewModelDraw(uint64_t frame) {
  ObjectMotionDrawIdentity draw;
  draw.vertex_shader_hash = 0x1111;
  draw.pixel_shader_hash = 0x2222;
  draw.index_buffer_type = 1;
  draw.vertex_count = 3000;
  draw.primitive_type = 4;
  draw.index_format = 0;
  draw.index_offset = 0;
  // Rebuilt every frame in a ring buffer.
  draw.guest_index_base = 0x40000000 + frame * 0x10000;
  draw.vertex_fetch_addresses = {0x50000000 + frame * 0x20000, 0x60000000 + frame * 0x20000};
  return draw;
}
}  // namespace

TEST_CASE("A depth band draw is the same draw from other per-frame buffers",
          "[graphics][native][motion]") {
  CHECK(ObjectMotionKeyWords(ViewModelDraw(1), true) == ObjectMotionKeyWords(ViewModelDraw(2), true));
  // Outside a band the buffers tell draws apart, as before.
  CHECK(ObjectMotionKeyWords(ViewModelDraw(1), false) != ObjectMotionKeyWords(ViewModelDraw(2), false));
  // Other shaders or counts are another draw in a band too.
  ObjectMotionDrawIdentity other = ViewModelDraw(1);
  other.pixel_shader_hash = 0x3333;
  CHECK(ObjectMotionKeyWords(other, true) != ObjectMotionKeyWords(ViewModelDraw(1), true));
  other = ViewModelDraw(1);
  other.vertex_count = 2997;
  CHECK(ObjectMotionKeyWords(other, true) != ObjectMotionKeyWords(ViewModelDraw(1), true));
}

TEST_CASE("Outside a band the key words are the draw's identity in order",
          "[graphics][native][motion]") {
  const ObjectMotionDrawIdentity draw = ViewModelDraw(7);
  const std::array<uint64_t, 10> expected{draw.vertex_shader_hash,
                                          draw.pixel_shader_hash,
                                          draw.guest_index_base,
                                          draw.index_buffer_type,
                                          draw.vertex_count,
                                          draw.primitive_type,
                                          draw.index_format,
                                          draw.index_offset,
                                          draw.vertex_fetch_addresses[0],
                                          draw.vertex_fetch_addresses[1]};
  CHECK(ObjectMotionKeyWords(draw, false) == expected);
}
