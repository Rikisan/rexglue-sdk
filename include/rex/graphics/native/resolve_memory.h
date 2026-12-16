/**
 * @file        graphics/native/resolve_memory.h
 * @brief       Native renderer: resolves written into guest memory (the shared memory)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              The SDK's resolve copy shaders and their use in VulkanRenderTargetCache::Resolve
 *              (Xenia, Copyright 2022 Ben Vanik, BSD license); the EDRAM layout of
 *              shaders/edram.xesli (XeEdramOffsetBytes).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include <rex/graphics/native/command_recorder.h>
#include <rex/graphics/native/resolve_destination.h>
#include <rex/graphics/native/scale.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/xenos.h>
#include <rex/ui/vulkan/api.h>

namespace rex::memory {
class Memory;
}  // namespace rex::memory

namespace rex::graphics {
class RegisterFile;
}  // namespace rex::graphics

namespace rex::graphics::native {

class NativeSharedMemory;
class RenderTargets;
class Submitter;
struct RenderTarget;

// What xenos does for every resolve: the guest's texture bytes in memory. The
// source render target's samples over the resolve's EDRAM tiles are stored
// into an EDRAM buffer in the SDK's layout (raw 32/64-bit cells), then the
// SDK's precompiled resolve copy shaders (draw_util::ResolveInfo::GetCopyShader)
// write the destination into the shared memory: tiled, in its format and
// endianness, with the exponent bias, sample selection and k_DXT3A_AS_1_1_1_1.
// Textures loaded from that memory (other formats than the resolve's, offsets
// into it) and the CPU (readback) then see what the GPU would have written.
// At a resolution scale, the host pixel at each guest pixel's centre.
class ResolveMemory {
 public:
  ResolveMemory() = default;
  ResolveMemory(const ResolveMemory&) = delete;
  ResolveMemory& operator=(const ResolveMemory&) = delete;
  ~ResolveMemory();

  bool Initialize(Submitter& submitter, RenderTargets& render_targets,
                  NativeSharedMemory& shared_memory);
  // The caller has waited for the GPU.
  void Shutdown();

  // The copy of the current resolve (the registers) from `source`, which owns
  // its tiles (claimed), into the shared memory: outside the draws' render
  // pass, before the resolve's clears. False if nothing was written (an empty
  // or unsupported copy); written_* the range written then.
  // native_resolve_memory_lazy: a direct colour copy (native_resolve_direct:
  // one sample, from the target's pixel (0, 0), the whole shared memory bound)
  // prepared by Resolve and recorded later by ExecuteDeferred, reading the
  // target or another image holding the same host values from (0, 0).
  struct DeferredWrite {
    ResolveWriteCoverage coverage;
    bool valid = false;
    // A copy the SDK's full shader converts (from another image: the texture
    // write shader, packing the destination format; from the target: the
    // dump and that copy), else native_resolve_direct's.
    bool converting = false;
    // A depth copy (native_resolve_direct's depth shader from the target; from
    // the texture and a stencil snapshot: ExecuteDeferredDepth).
    bool depth = false;
    // The direct shader's push constants (DirectConstants in the .cpp); for
    // a converting copy its first five words.
    uint32_t constants[12] = {};
    // A converting copy done from the target: the dump's span, and the SDK's
    // copy (shader index, constants, groups).
    uint32_t dump_base = 0, dump_pitch = 0, dump_row_length = 0, dump_rows = 0;
    xenos::MsaaSamples dump_msaa = xenos::MsaaSamples::k1X;
    uint32_t dump_sample_mask = 0;
    uint32_t copy_shader = 0;
    uint32_t copy_constants[16] = {};
    uint32_t copy_groups_x = 0, copy_groups_y = 0;
    uint32_t groups_x = 0;
    uint32_t groups_y = 0;
    // The copy's size in pixels (whole 8x8 groups).
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t written_start = 0;
    uint32_t written_length = 0;
  };
  // With `defer`, a copy that can be deferred is only prepared: written_*
  // and the shared memory's state are as if it was written, nothing is
  // recorded, and defer->valid is set. Any other copy is written as without.
  bool Resolve(const RegisterFile& regs, const memory::Memory& memory, RenderTarget& source,
               uint32_t& written_start_out, uint32_t& written_length_out,
               DeferredWrite* defer = nullptr);
  // Records a prepared copy reading `source` (the target it was prepared
  // from, still holding the resolve's pixels), outside the draws' render pass.
  bool ExecuteDeferred(const DeferredWrite& write, RenderTarget& source);
  // Records a prepared copy reading `view` (a 2D view of a single-sampled
  // image of the target's host format, the copy's pixel (x, y) at its texel
  // (x, y), at least the copy's size, in the shader read-only layout).
  // scale4 above kScale4Min (a raw colour copy only): the image at that
  // resolution scale, the copy's pixel (x, y) at host texel (x, y) scaled, as
  // the target held it (a resolve image the copy went into from the origin).
  bool ExecuteDeferred(const DeferredWrite& write, VkImageView view, uint32_t view_width,
                       uint32_t view_height, uint32_t scale4 = kScale4Min);
  struct StencilSnapshot {
    VkBuffer buffer = VK_NULL_HANDLE;
    // Zero for a buffered snapshot, otherwise one plus the known byte.
    uint32_t uniform_byte_plus_one = 0;
    explicit operator bool() const { return buffer != VK_NULL_HANDLE || uniform_byte_plus_one; }
  };
  // Depth: the target's stencil over a prepared copy (from its (0, 0), one
  // sample, at 1x) kept for later. The previous snapshot at this destination
  // has been consumed or superseded.
  StencilSnapshot SnapshotStencil(RenderTarget& source, const DeferredWrite& write,
                                  uint32_t dest_base);
  // A prepared depth copy from the texture the resolve pass drew it into
  // (`view`, R32 float, in the shader read layout) and that snapshot.
  bool ExecuteDeferredDepth(const DeferredWrite& write, VkImageView view, uint32_t view_width,
                            uint32_t view_height, StencilSnapshot stencil, uint32_t first_row = 0);

 private:
  // The direct shader over the copy (8x8 pixels a group) into the shared
  // memory, its source set bound, outside the draws' render pass (the source
  // already in its read layout).
  bool RecordDirect(const uint32_t (&constants)[12], uint32_t groups_x, uint32_t groups_y,
                    VkDescriptorSet source_set, VkDescriptorSet dest_set, VkPipeline pipeline,
                    uint32_t written_start, uint32_t written_length);
  VkPipeline GetTextureWritePipeline(const DeferredWrite& write);
  struct Source {
    VkImageView depth_view = VK_NULL_HANDLE;
    VkImageView stencil_view = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
  };
  const Source* GetSource(RenderTarget& source);
  VkDescriptorSet AllocateSet(VkDescriptorSetLayout layout);
  // The resolve's EDRAM tiles (span_base + row * span_pitch + column) as
  // `target` holds them into the EDRAM buffer: the samples in `sample_mask`
  // (a bit per sample index of the resolve's MSAA, view_msaa).
  bool Dump(RenderTarget& target, uint32_t span_base, uint32_t span_pitch, uint32_t span_columns,
            uint32_t span_rows, xenos::MsaaSamples view_msaa, uint32_t sample_mask);
  void ComputeBarrier(CommandRecorder* command_buffer);
  void LogOnce(uint32_t reason_bit, const char* message);

  Submitter* submitter_ = nullptr;
  RenderTargets* render_targets_ = nullptr;
  NativeSharedMemory* shared_memory_ = nullptr;

  // 2048 tiles of 80x16 32-bit samples.
  VkBuffer edram_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory edram_memory_ = VK_NULL_HANDLE;

  // Storage buffer, compute.
  VkDescriptorSetLayout storage_set_layout_ = VK_NULL_HANDLE;
  // Two sampled images, compute (colour, or depth and stencil).
  VkDescriptorSetLayout source_set_layout_ = VK_NULL_HANDLE;
  std::vector<VkDescriptorPool> pools_;
  uint32_t pool_sets_left_ = 0;
  VkDescriptorSet edram_set_ = VK_NULL_HANDLE;
  // The whole shared memory, when maxStorageBufferRange allows it; else a set
  // per resolve (freed after its submission).
  VkDescriptorSet shared_memory_set_ = VK_NULL_HANDLE;
  VkDescriptorPool transient_pool_ = VK_NULL_HANDLE;
  // ExecuteDeferred's image sets (source_set_layout_), freed after their
  // submission.
  VkDescriptorPool image_source_pool_ = VK_NULL_HANDLE;

  // The dump: set 0 the source, set 1 the EDRAM buffer.
  VkPipelineLayout dump_layout_ = VK_NULL_HANDLE;
  // By src depth << 1 | src multisampled.
  std::array<VkPipeline, 4> dump_pipelines_{};
  // native_resolve_direct: set 0 the source, set 1 the destination; by src
  // depth << 1 | src multisampled (null if its shader failed to compile).
  VkPipelineLayout direct_layout_ = VK_NULL_HANDLE;
  std::array<VkPipeline, 4> direct_pipelines_{};
  // native_resolve_memory_lazy: converting copies from an image (the direct
  // layout).
  VkPipeline texture_write_pipeline_ = VK_NULL_HANDLE;
  // Vector RGBA16F stores from the fixed16 and 7e3 EDRAM formats.
  std::array<VkPipeline, 2> texture_write_rgba16f_pipelines_{};
  // native_resolve_memory_lazy, depth: the snapshot pipeline (the direct
  // layout); the write's set (texture, snapshot), layout, pipeline and pool;
  // the snapshot buffers by destination base.
  VkPipeline stencil_snapshot_pipeline_ = VK_NULL_HANDLE;
  VkPipeline stencil_snapshot_byte_store_pipeline_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout depth_write_set_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout depth_write_layout_ = VK_NULL_HANDLE;
  VkPipeline depth_write_pipeline_ = VK_NULL_HANDLE;
  VkPipeline uniform_stencil_depth_write_pipeline_ = VK_NULL_HANDLE;
  VkDescriptorPool depth_write_pool_ = VK_NULL_HANDLE;
  struct StencilSnapshotBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
  };
  std::unordered_map<uint32_t, StencilSnapshotBuffer> stencil_snapshots_;
  uint64_t direct_resolves_ = 0;
  // The SDK's copy shaders: set 0 the EDRAM buffer, set 1 the destination.
  VkPipelineLayout copy_layout_ = VK_NULL_HANDLE;
  std::array<VkPipeline, size_t(draw_util::ResolveCopyShaderIndex::kCount)> copy_pipelines_{};

  std::unordered_map<const RenderTarget*, Source> sources_;
  uint32_t logged_ = 0;
};

}  // namespace rex::graphics::native
