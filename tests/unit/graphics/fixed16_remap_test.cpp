/**
 * @file        graphics/fixed16_remap_test.cpp
 * @brief       Tests for which outputs of a 16-bit fixed render target take the SNORM remap
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/draw.h>

using namespace rex::graphics;

namespace {

reg::RB_BLENDCONTROL Blend(xenos::BlendFactor color_src, xenos::BlendOp color_op,
                           xenos::BlendFactor color_dest, xenos::BlendFactor alpha_src,
                           xenos::BlendOp alpha_op, xenos::BlendFactor alpha_dest) {
  reg::RB_BLENDCONTROL blend = {};
  blend.color_srcblend = color_src;
  blend.color_comb_fcn = color_op;
  blend.color_destblend = color_dest;
  blend.alpha_srcblend = alpha_src;
  blend.alpha_comb_fcn = alpha_op;
  blend.alpha_destblend = alpha_dest;
  return blend;
}

reg::RB_BLENDCONTROL Opaque() {
  return Blend(xenos::BlendFactor::kOne, xenos::BlendOp::kAdd, xenos::BlendFactor::kZero,
               xenos::BlendFactor::kOne, xenos::BlendOp::kAdd, xenos::BlendFactor::kZero);
}

}  // namespace

TEST_CASE("Fixed16 remap: opaque draws remap what the target stores", "[graphics][fixed16]") {
  bool color, alpha;
  draw_util::GetFixed16RemappedOutputs(Opaque(), true, true, color, alpha);
  CHECK(color);
  CHECK(alpha);
  // An alpha the draw doesn't write is only a blend factor.
  draw_util::GetFixed16RemappedOutputs(Opaque(), true, false, color, alpha);
  CHECK(color);
  CHECK_FALSE(alpha);
  // k_16_16 stores no alpha.
  draw_util::GetFixed16RemappedOutputs(Opaque(), false, true, color, alpha);
  CHECK(color);
  CHECK_FALSE(alpha);
}

TEST_CASE("Fixed16 remap: source factors reading the destination take none",
          "[graphics][fixed16]") {
  bool color, alpha;
  auto multiply = Blend(xenos::BlendFactor::kDstColor, xenos::BlendOp::kAdd,
                        xenos::BlendFactor::kZero, xenos::BlendFactor::kDstAlpha,
                        xenos::BlendOp::kAdd, xenos::BlendFactor::kZero);
  draw_util::GetFixed16RemappedOutputs(multiply, true, true, color, alpha);
  CHECK_FALSE(color);
  CHECK_FALSE(alpha);
  // In the alpha control a color factor is the alpha one, which k_16_16 lacks.
  auto alpha_by_color = Blend(xenos::BlendFactor::kOne, xenos::BlendOp::kAdd,
                              xenos::BlendFactor::kZero, xenos::BlendFactor::kDstColor,
                              xenos::BlendOp::kAdd, xenos::BlendFactor::kZero);
  draw_util::GetFixed16RemappedOutputs(alpha_by_color, true, true, color, alpha);
  CHECK(color);
  CHECK_FALSE(alpha);
  auto by_dest_alpha = Blend(xenos::BlendFactor::kDstAlpha, xenos::BlendOp::kAdd,
                             xenos::BlendFactor::kZero, xenos::BlendFactor::kOne,
                             xenos::BlendOp::kAdd, xenos::BlendFactor::kZero);
  draw_util::GetFixed16RemappedOutputs(by_dest_alpha, false, false, color, alpha);
  CHECK(color);
  draw_util::GetFixed16RemappedOutputs(by_dest_alpha, true, true, color, alpha);
  CHECK_FALSE(color);
  CHECK(alpha);
}

TEST_CASE("Fixed16 remap: MIN and MAX apply no factors", "[graphics][fixed16]") {
  bool color, alpha;
  auto min_max = Blend(xenos::BlendFactor::kDstColor, xenos::BlendOp::kMin,
                       xenos::BlendFactor::kZero, xenos::BlendFactor::kDstAlpha,
                       xenos::BlendOp::kMax, xenos::BlendFactor::kZero);
  draw_util::GetFixed16RemappedOutputs(min_max, true, true, color, alpha);
  CHECK(color);
  CHECK(alpha);
}
