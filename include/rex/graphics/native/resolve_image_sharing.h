// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
#pragma once
#include <cstdint>

namespace rex::graphics::native {
enum class ResolveSharingGuard : uint32_t { kSource, kShape, kFormat, kSigned, kMemory, kCount };

struct ResolveSharingInput {
  bool exact_copy = false, plain_format = false, single_layer_2d = false;
  bool replacement = false, has_mips = false, signed_separate = false;
  uint32_t scale4 = 0, image_width = 0, image_height = 0;
  uint32_t texture_width = 0, texture_height = 0;
  uint32_t image_format = 0, unsigned_format = 0, signed_format = 0;
};

// kCount means accepted. View formats must be identical: resolve images were
// not created with the texture cache's mutable-format list.
inline ResolveSharingGuard CheckResolveImageSharing(const ResolveSharingInput& input) {
  if (!input.exact_copy || input.scale4 != 4)
    return ResolveSharingGuard::kSource;
  if (!input.single_layer_2d || input.replacement || input.has_mips || !input.image_width ||
      !input.image_height || input.image_width != input.texture_width ||
      input.image_height != input.texture_height)
    return ResolveSharingGuard::kShape;
  if (!input.plain_format || !input.image_format || input.image_format != input.unsigned_format)
    return ResolveSharingGuard::kFormat;
  if (input.signed_separate || input.unsigned_format != input.signed_format)
    return ResolveSharingGuard::kSigned;
  return ResolveSharingGuard::kCount;
}
}  // namespace rex::graphics::native
