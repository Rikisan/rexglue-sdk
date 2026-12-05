// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
#pragma once
#include <rex/graphics/native/gpu_operations.h>

namespace rex::graphics::native {
class Submitter;
struct RenderTarget;
GpuOperationSurface DescribeGpuSurface(const RenderTarget& target);

// Nested scopes restore their parent. Disabled: no key construction, lookup,
// timestamp or command recording. No submission boundaries are introduced.
class GpuOperationScope {
 public:
  explicit GpuOperationScope(Submitter& submitter);
  ~GpuOperationScope();
  GpuOperationScope(const GpuOperationScope&) = delete;
  GpuOperationScope& operator=(const GpuOperationScope&) = delete;
  explicit operator bool() const { return submitter_ != nullptr; }
  void Begin(const GpuOperationKey& key);
  void Count(uint64_t rectangles, uint64_t host_pixels, uint64_t issued_draws = 0) {
    if (id_ != GpuOperationTable::kNone)
      table_->Count(id_, rectangles, host_pixels, issued_draws);
  }

 private:
  Submitter* submitter_ = nullptr;
  GpuOperationTable* table_ = nullptr;
  uint32_t id_ = GpuOperationTable::kNone, previous_ = GpuOperationTable::kNone;
};
}  // namespace rex::graphics::native
