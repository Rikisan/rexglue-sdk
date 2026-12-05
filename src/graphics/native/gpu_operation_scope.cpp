// Copyright (c) 2026 ReXGlue fork contributors. BSD-3-Clause.
#include <rex/graphics/native/gpu_operation_scope.h>
#include <rex/graphics/native/render_targets.h>
#include <rex/graphics/native/submission.h>

namespace rex::graphics::native {
GpuOperationSurface DescribeGpuSurface(const RenderTarget& t) {
  return {uint32_t(t.depth),   t.format, uint32_t(t.vk_format), t.base_tiles, t.pitch,
          uint32_t(t.samples), t.scale4, t.host_width,          t.host_height};
}
GpuOperationScope::GpuOperationScope(Submitter& submitter) {
  if (submitter.gpu_time_by_operation()) {
    submitter_ = &submitter;
    table_ = &submitter.gpu_operations();
  }
}
GpuOperationScope::~GpuOperationScope() {
  if (id_ != GpuOperationTable::kNone)
    submitter_->ExchangeGpuOperation(previous_);
}
void GpuOperationScope::Begin(const GpuOperationKey& key) {
  if (!submitter_ || id_ != GpuOperationTable::kNone)
    return;
  id_ = submitter_->gpu_operations().Intern(key);
  submitter_->gpu_operations().CountCall(id_);
  previous_ = submitter_->ExchangeGpuOperation(id_);
}
uint32_t Submitter::ExchangeGpuOperation(uint32_t operation) {
  const uint32_t previous = active_gpu_operation_;
  active_gpu_operation_ = operation;
  if (recorder_) {
    MarkGpu(gpu_kind(), recorder_->is_writing_hoisted() ? gpu_pass_hoisted_ : gpu_pass_main_);
  }
  return previous;
}
}  // namespace rex::graphics::native
