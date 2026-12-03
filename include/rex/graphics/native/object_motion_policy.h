/**
 * @file        graphics/native/object_motion_policy.h
 * @brief       Native renderer: which scene draws object motion keeps, and how it finds them again
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              Depth band rules derived from 2023PerfectDark/Perfect-Dark-Zero-Reinstated
 *              v143 (src/graphics/native/command_processor.cpp, object_motion.cpp), MIT License.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <cmath>
#include <cstdint>

namespace rex::graphics::native {

// A draw squeezed into a narrow band of the depth range (its viewport's
// maxDepth - minDepth): a title's first-person view model (hands and weapon)
// drawn in front of the scene with its own field of view. Such draws often
// come from per-frame buffers and may write depth in their pixel shader.
constexpr float kObjectMotionDepthBandMaxRange = 0.01f;

constexpr bool IsObjectMotionDepthBand(float min_depth, float max_depth) {
  const float range = max_depth > min_depth ? max_depth - min_depth : min_depth - max_depth;
  return range < kObjectMotionDepthBandMaxRange;
}

// A pixel shader writing depth hides where the draw's interpolated depth is
// the visible one, so such draws are kept only in a depth band, where the band
// itself says it (ObjectMotionMatch::kDepthBand).
constexpr bool IsObjectMotionCapturable(bool depth_band, bool pixel_shader_writes_depth) {
  return !pixel_shader_writes_depth || depth_band;
}

// How the motion pass (ObjectMotion::Record) decides that the draw is the
// visible surface at a pixel. The constant is the pass's sample_offset.z.
enum class ObjectMotionMatch : uint32_t {
  // Its depth there is the retained depth (the general case).
  kExactDepth = 0,
  // The retained depth is inside its viewport's depth band: for a depth
  // band draw whose pixel shader writes depth. Where two such draws overlap,
  // the later one's motion is kept.
  kDepthBand = 1,
};

constexpr ObjectMotionMatch GetObjectMotionMatch(bool depth_band, bool pixel_shader_writes_depth) {
  return depth_band && pixel_shader_writes_depth ? ObjectMotionMatch::kDepthBand
                                                 : ObjectMotionMatch::kExactDepth;
}

// The motion pass's fragment test (object_motion.cpp kFragmentShader), for
// the tests: `depth` the draw's own (its depth range applied), `stored` the
// retained depth, `min_depth` and `max_depth` its viewport's (either order,
// as the shader's min/max of c.depth.zw).
inline bool IsObjectMotionVisibleSurface(ObjectMotionMatch match, float depth, float stored,
                                         float min_depth, float max_depth) {
  if (match == ObjectMotionMatch::kDepthBand) {
    const float band_min = min_depth < max_depth ? min_depth : max_depth;
    const float band_max = min_depth < max_depth ? max_depth : min_depth;
    return stored >= band_min - 1e-4f && stored <= band_max + 1e-4f;
  }
  return std::abs(depth - stored) <= 1e-6f + 1e-4f * std::abs(stored);
}

// What a captured draw is matched by across frames (ties: its constants).
struct ObjectMotionDrawIdentity {
  uint64_t vertex_shader_hash = 0;
  uint64_t pixel_shader_hash = 0;
  uint64_t guest_index_base = 0;
  uint64_t index_buffer_type = 0;
  uint64_t vertex_count = 0;
  uint64_t primitive_type = 0;
  uint64_t index_format = 0;
  uint64_t index_offset = 0;  // VGT_INDX_OFFSET.
  std::array<uint64_t, 2> vertex_fetch_addresses{};
};

// The words hashed into ObjectMotion::Draw::key. A depth band draw leaves out
// its index and vertex buffer addresses: a view model is often rebuilt in
// per-frame buffers, so they would never match the previous frame's; its
// shaders, counts and topology identify it.
constexpr std::array<uint64_t, 10> ObjectMotionKeyWords(const ObjectMotionDrawIdentity& draw,
                                                        bool depth_band) {
  return {draw.vertex_shader_hash,
          draw.pixel_shader_hash,
          depth_band ? 0 : draw.guest_index_base,
          draw.index_buffer_type,
          draw.vertex_count,
          draw.primitive_type,
          draw.index_format,
          draw.index_offset,
          depth_band ? 0 : draw.vertex_fetch_addresses[0],
          depth_band ? 0 : draw.vertex_fetch_addresses[1]};
}

}  // namespace rex::graphics::native
