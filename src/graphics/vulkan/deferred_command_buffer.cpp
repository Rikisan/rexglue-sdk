/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <rex/assert.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/vulkan/command_processor.h>
#include <rex/graphics/vulkan/deferred_command_buffer.h>
#include <rex/graphics/vulkan/render_area.h>
#include <rex/math.h>

// Read at the start of each replay (Execute, ExecuteStreams).
REXCVAR_DEFINE_BOOL(vulkan_tight_render_area, false, "GPU/Vulkan",
                    "Begin each render pass (xenos and native) with a render area that covers only "
                    "what its draws and clears can write (the scissors in effect at its draws and "
                    "its clear rectangles) instead of the whole render target, so tile-based GPUs "
                    "(phones, some integrated GPUs) load and store less memory. A pass that clears "
                    "its attachments when it begins, or has a draw with no known scissor, keeps "
                    "the whole area. Costs a second walk over each pass's commands on the "
                    "replaying thread; no gain expected on desktop GPUs")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(vulkan_merge_adjacent_barriers, false, "GPU/Vulkan",
                    "Pipeline barriers recorded one after another, with only binds, push "
                    "constants and dynamic state between them, are executed as one "
                    "vkCmdPipelineBarrier (stage masks joined, barrier arrays joined): fewer "
                    "points where the graphics card waits for earlier work")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace rex::graphics::vulkan {

DeferredCommandBuffer::DeferredCommandBuffer(const VulkanCommandProcessor& command_processor,
                                             size_t initial_size)
    : command_processor_(&command_processor) {
  command_stream_.reserve(initial_size / sizeof(uintmax_t));
}

DeferredCommandBuffer::DeferredCommandBuffer(const ui::vulkan::VulkanDevice* vulkan_device,
                                             size_t initial_size)
    : vulkan_device_(vulkan_device) {
  command_stream_.reserve(initial_size / sizeof(uintmax_t));
  // The device's breadcrumbs exist from its creation (the command processor's
  // buffer is told in its SetupContext).
  count_breadcrumb_work_ = vulkan_device && vulkan_device->HasBreadcrumbs();
}

const ui::vulkan::VulkanDevice::Functions& DeferredCommandBuffer::functions() const {
  return vulkan_device_ ? vulkan_device_->functions()
                        : command_processor_->GetVulkanDevice()->functions();
}

void DeferredCommandBuffer::Reset() {
  command_stream_.clear();
  hoisted_stream_.clear();
  write_stream_ = &command_stream_;
  breadcrumb_work_ = ui::GpuBreadcrumbWork();
}

size_t DeferredCommandBuffer::CmdHoistPoint() {
  assert_true(write_stream_ == &command_stream_);
  auto& args = *reinterpret_cast<ArgsHoistedCommands*>(
      WriteCommand(Command::kHoistedCommands, sizeof(ArgsHoistedCommands)));
  args.begin = hoisted_stream_.size();
  args.end = args.begin;
  return size_t(reinterpret_cast<const uintmax_t*>(&args) - command_stream_.data());
}

void DeferredCommandBuffer::ExtendHoistPoint(size_t hoist_point) {
  assert_true(hoist_point < command_stream_.size());
  auto& args = *reinterpret_cast<ArgsHoistedCommands*>(command_stream_.data() + hoist_point);
  assert_true(args.begin <= hoisted_stream_.size());
  args.end = hoisted_stream_.size();
}

void DeferredCommandBuffer::Execute(VkCommandBuffer command_buffer) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  merge_barriers_ = REXCVAR_GET(vulkan_merge_adjacent_barriers);
  tight_render_area_ = REXCVAR_GET(vulkan_tight_render_area);
  tight_has_scissor_ = false;
  ExecuteStream(command_buffer, command_stream_.data(), command_stream_.size(),
                hoisted_stream_.data());
}

void DeferredCommandBuffer::ExecuteStreams(VkCommandBuffer command_buffer,
                                           const Streams& streams) const {
  // Read here too: with vulkan_threaded_submission this is the only entry, on
  // the replay thread, which alone uses the merge scratch.
  merge_barriers_ = REXCVAR_GET(vulkan_merge_adjacent_barriers);
  tight_render_area_ = REXCVAR_GET(vulkan_tight_render_area);
  tight_has_scissor_ = false;
  ExecuteStream(command_buffer, streams.main.data(), streams.main.size(), streams.hoisted.data());
}

// Commands that only set state for later draws and dispatches: a barrier may
// be executed before them instead of after.
bool DeferredCommandBuffer::IsStateCommand(Command command) {
  switch (command) {
    case Command::kVkBindDescriptorSets:
    case Command::kVkBindIndexBuffer:
    case Command::kVkBindPipeline:
    case Command::kVkBindVertexBuffers:
    case Command::kVkPushConstants:
    case Command::kVkSetBlendConstants:
    case Command::kVkSetDepthBias:
    case Command::kVkSetDepthBias2EXT:
    case Command::kVkSetScissor:
    case Command::kVkSetStencilCompareMask:
    case Command::kVkSetStencilReference:
    case Command::kVkSetStencilWriteMask:
    case Command::kVkSetViewport:
      return true;
    default:
      return false;
  }
}

DeferredCommandBuffer::BarrierArrays DeferredCommandBuffer::GetBarrierArrays(
    const ArgsVkPipelineBarrier& args) {
  BarrierArrays arrays;
  const uint8_t* args_bytes = reinterpret_cast<const uint8_t*>(&args);
  size_t barrier_offset_bytes = sizeof(ArgsVkPipelineBarrier);
  if (args.memory_barrier_count) {
    barrier_offset_bytes = rex::align(barrier_offset_bytes, alignof(VkMemoryBarrier));
    arrays.memory = reinterpret_cast<const VkMemoryBarrier*>(args_bytes + barrier_offset_bytes);
    barrier_offset_bytes += sizeof(VkMemoryBarrier) * args.memory_barrier_count;
  }
  if (args.buffer_memory_barrier_count) {
    barrier_offset_bytes = rex::align(barrier_offset_bytes, alignof(VkBufferMemoryBarrier));
    arrays.buffer =
        reinterpret_cast<const VkBufferMemoryBarrier*>(args_bytes + barrier_offset_bytes);
    barrier_offset_bytes += sizeof(VkBufferMemoryBarrier) * args.buffer_memory_barrier_count;
  }
  if (args.image_memory_barrier_count) {
    barrier_offset_bytes = rex::align(barrier_offset_bytes, alignof(VkImageMemoryBarrier));
    arrays.image =
        reinterpret_cast<const VkImageMemoryBarrier*>(args_bytes + barrier_offset_bytes);
    barrier_offset_bytes += sizeof(VkImageMemoryBarrier) * args.image_memory_barrier_count;
  }
  arrays.end_offset_bytes = barrier_offset_bytes;
  return arrays;
}

bool DeferredCommandBuffer::MergeBarriersAt(VkCommandBuffer command_buffer,
                                            const uintmax_t*& stream, size_t& stream_remaining,
                                            const uintmax_t* hoisted_stream) const {
  // stream is at the first barrier's arguments. Barriers with dependency flags
  // or sample locations are executed as they are, and a second barrier on an
  // image ends the run (two layout transitions must stay in order).
  const auto& first = *reinterpret_cast<const ArgsVkPipelineBarrier*>(stream);
  if (first.dependency_flags || first.sample_locations_info_count) {
    return false;
  }
  const auto& first_header =
      *reinterpret_cast<const CommandHeader*>(stream - kCommandHeaderSizeElements);
  const uintmax_t* scan = stream + first_header.arguments_size_elements;
  size_t scan_remaining = stream_remaining - first_header.arguments_size_elements;

  merged_args_.clear();
  merge_state_commands_.clear();
  merge_images_.clear();
  merged_args_.push_back(&first);
  {
    const BarrierArrays arrays = GetBarrierArrays(first);
    for (uint32_t i = 0; i < first.image_memory_barrier_count; ++i) {
      merge_images_.push_back(arrays.image[i].image);
    }
  }
  // State commands between the barriers are executed after the merged one;
  // the ones after the last barrier taken stay in the stream.
  size_t state_commands_taken = 0;
  const uintmax_t* run_end = scan;
  size_t run_end_remaining = scan_remaining;
  while (scan_remaining) {
    const CommandHeader& header = *reinterpret_cast<const CommandHeader*>(scan);
    const size_t command_elements = kCommandHeaderSizeElements + header.arguments_size_elements;
    if (IsStateCommand(header.command)) {
      merge_state_commands_.push_back(scan);
    } else if (header.command == Command::kVkPipelineBarrier) {
      const auto& barrier =
          *reinterpret_cast<const ArgsVkPipelineBarrier*>(scan + kCommandHeaderSizeElements);
      if (barrier.dependency_flags || barrier.sample_locations_info_count) {
        break;
      }
      const BarrierArrays arrays = GetBarrierArrays(barrier);
      bool same_image = false;
      for (uint32_t i = 0; i < barrier.image_memory_barrier_count && !same_image; ++i) {
        same_image = std::find(merge_images_.begin(), merge_images_.end(),
                               arrays.image[i].image) != merge_images_.end();
      }
      if (same_image) {
        break;
      }
      for (uint32_t i = 0; i < barrier.image_memory_barrier_count; ++i) {
        merge_images_.push_back(arrays.image[i].image);
      }
      merged_args_.push_back(&barrier);
      state_commands_taken = merge_state_commands_.size();
      run_end = scan + command_elements;
      run_end_remaining = scan_remaining - command_elements;
    } else {
      break;
    }
    scan += command_elements;
    scan_remaining -= command_elements;
  }
  if (merged_args_.size() < 2) {
    return false;
  }

  VkPipelineStageFlags src_stage_mask = 0;
  VkPipelineStageFlags dst_stage_mask = 0;
  merged_memory_barriers_.clear();
  merged_buffer_barriers_.clear();
  merged_image_barriers_.clear();
  for (const ArgsVkPipelineBarrier* barrier : merged_args_) {
    src_stage_mask |= barrier->src_stage_mask;
    dst_stage_mask |= barrier->dst_stage_mask;
    const BarrierArrays arrays = GetBarrierArrays(*barrier);
    if (barrier->memory_barrier_count) {
      merged_memory_barriers_.insert(merged_memory_barriers_.end(), arrays.memory,
                                     arrays.memory + barrier->memory_barrier_count);
    }
    if (barrier->buffer_memory_barrier_count) {
      merged_buffer_barriers_.insert(merged_buffer_barriers_.end(), arrays.buffer,
                                     arrays.buffer + barrier->buffer_memory_barrier_count);
    }
    if (barrier->image_memory_barrier_count) {
      merged_image_barriers_.insert(merged_image_barriers_.end(), arrays.image,
                                    arrays.image + barrier->image_memory_barrier_count);
    }
  }
  const ui::vulkan::VulkanDevice::Functions& dfn = functions();
  dfn.vkCmdPipelineBarrier(
      command_buffer, src_stage_mask, dst_stage_mask, 0, uint32_t(merged_memory_barriers_.size()),
      merged_memory_barriers_.data(), uint32_t(merged_buffer_barriers_.size()),
      merged_buffer_barriers_.data(), uint32_t(merged_image_barriers_.size()),
      merged_image_barriers_.data());
  // State commands never contain barriers, so their replay doesn't touch the
  // merge scratch.
  for (size_t i = 0; i < state_commands_taken; ++i) {
    const uintmax_t* command = merge_state_commands_[i];
    const CommandHeader& header = *reinterpret_cast<const CommandHeader*>(command);
    ExecuteStream(command_buffer, command,
                  kCommandHeaderSizeElements + header.arguments_size_elements, hoisted_stream);
  }
  stream = run_end;
  stream_remaining = run_end_remaining;
  return true;
}

// gears-of-war-2-pc-port 0089: walks a render pass's commands (from after its
// begin) and returns the render area its draws and clears can write. The
// scissor in effect at the begin is the one the replay last executed.
VkRect2D DeferredCommandBuffer::PassRenderArea(const uintmax_t* stream, size_t stream_remaining,
                                               const VkRect2D& full, VkRect2D scissor,
                                               bool has_scissor) {
  render_area::PassArea area;
  while (stream_remaining) {
    const CommandHeader& header = *reinterpret_cast<const CommandHeader*>(stream);
    stream += kCommandHeaderSizeElements;
    stream_remaining -= kCommandHeaderSizeElements;
    switch (header.command) {
      case Command::kVkEndRenderPass:
      case Command::kVkEndRendering:
        return render_area::TightRenderArea(area, full);
      case Command::kVkSetScissor: {
        auto& args = *reinterpret_cast<const ArgsVkSetScissor*>(stream);
        if (args.first_scissor == 0 && args.scissor_count >= 1) {
          scissor = *reinterpret_cast<const VkRect2D*>(
              reinterpret_cast<const uint8_t*>(stream) +
              rex::align(sizeof(ArgsVkSetScissor), alignof(VkRect2D)));
          has_scissor = true;
        }
      } break;
      case Command::kVkDraw:
      case Command::kVkDrawIndexed:
        render_area::AddDraw(area, has_scissor ? &scissor : nullptr);
        break;
      case Command::kVkClearAttachments: {
        auto& args = *reinterpret_cast<const ArgsVkClearAttachments*>(stream);
        size_t offset_bytes =
            rex::align(sizeof(ArgsVkClearAttachments), alignof(VkClearAttachment));
        offset_bytes = rex::align(offset_bytes + sizeof(VkClearAttachment) * args.attachment_count,
                                  alignof(VkClearRect));
        const VkClearRect* rects = reinterpret_cast<const VkClearRect*>(
            reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
        for (uint32_t i = 0; i < args.rect_count; ++i) {
          render_area::AddClearRect(area, rects[i].rect);
        }
      } break;
      default:
        break;
    }
    stream += header.arguments_size_elements;
    stream_remaining -= header.arguments_size_elements;
  }
  // The pass doesn't end in this stream: whatever follows may write anywhere.
  return full;
}

void DeferredCommandBuffer::ExecuteStream(VkCommandBuffer command_buffer, const uintmax_t* stream,
                                          size_t stream_remaining,
                                          const uintmax_t* hoisted_stream) const {
  const ui::vulkan::VulkanDevice::Functions& dfn = functions();
  while (stream_remaining) {
    const CommandHeader& header = *reinterpret_cast<const CommandHeader*>(stream);
    stream += kCommandHeaderSizeElements;
    stream_remaining -= kCommandHeaderSizeElements;

    switch (header.command) {
      case Command::kVkBeginRenderPass: {
        auto& args = *reinterpret_cast<const ArgsVkBeginRenderPass*>(stream);
        size_t offset_bytes = sizeof(ArgsVkBeginRenderPass);
        VkRenderPassBeginInfo render_pass_begin_info;
        render_pass_begin_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        render_pass_begin_info.pNext = nullptr;
        render_pass_begin_info.renderPass = args.render_pass;
        render_pass_begin_info.framebuffer = args.framebuffer;
        // A pass with clear values clears its attachments' render area when it
        // begins: that one keeps the whole area.
        render_pass_begin_info.renderArea =
            tight_render_area_ && !args.clear_value_count
                ? PassRenderArea(stream + header.arguments_size_elements,
                                 stream_remaining - header.arguments_size_elements,
                                 args.render_area, tight_scissor_, tight_has_scissor_)
                : args.render_area;
        render_pass_begin_info.clearValueCount = args.clear_value_count;
        if (render_pass_begin_info.clearValueCount) {
          offset_bytes = rex::align(offset_bytes, alignof(VkClearValue));
          render_pass_begin_info.pClearValues = reinterpret_cast<const VkClearValue*>(
              reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
          offset_bytes += sizeof(VkClearValue) * render_pass_begin_info.clearValueCount;
        } else {
          render_pass_begin_info.pClearValues = nullptr;
        }
        VkAttachmentSampleLocationsEXT initial_sample_locations;
        VkSubpassSampleLocationsEXT post_sample_locations;
        VkRenderPassSampleLocationsBeginInfoEXT sample_locations_begin;
        if (args.sample_locations_count) {
          offset_bytes = rex::align(offset_bytes, alignof(VkSampleLocationEXT));
          initial_sample_locations.attachmentIndex = 0;
          auto& info = initial_sample_locations.sampleLocationsInfo;
          info.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT;
          info.pNext = nullptr;
          info.sampleLocationsPerPixel = args.sample_locations_per_pixel;
          info.sampleLocationGridSize = args.sample_location_grid_size;
          info.sampleLocationsCount = args.sample_locations_count;
          info.pSampleLocations = reinterpret_cast<const VkSampleLocationEXT*>(
              reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
          post_sample_locations.subpassIndex = 0;
          post_sample_locations.sampleLocationsInfo = info;
          sample_locations_begin.sType =
              VK_STRUCTURE_TYPE_RENDER_PASS_SAMPLE_LOCATIONS_BEGIN_INFO_EXT;
          sample_locations_begin.pNext = nullptr;
          sample_locations_begin.attachmentInitialSampleLocationsCount =
              args.has_depth_attachment ? 1 : 0;
          sample_locations_begin.pAttachmentInitialSampleLocations = &initial_sample_locations;
          sample_locations_begin.postSubpassSampleLocationsCount = 1;
          sample_locations_begin.pPostSubpassSampleLocations = &post_sample_locations;
          render_pass_begin_info.pNext = &sample_locations_begin;
        }
        dfn.vkCmdBeginRenderPass(command_buffer, &render_pass_begin_info, args.contents);
      } break;

      case Command::kVkBeginQuery: {
        auto& args = *reinterpret_cast<const ArgsVkBeginQuery*>(stream);
        dfn.vkCmdBeginQuery(command_buffer, args.query_pool, args.query, args.flags);
      } break;

      case Command::kVkBindDescriptorSets: {
        auto& args = *reinterpret_cast<const ArgsVkBindDescriptorSets*>(stream);
        size_t offset_bytes =
            rex::align(sizeof(ArgsVkBindDescriptorSets), alignof(VkDescriptorSet));
        const VkDescriptorSet* descriptor_sets = reinterpret_cast<const VkDescriptorSet*>(
            reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
        offset_bytes += sizeof(VkDescriptorSet) * args.descriptor_set_count;
        const uint32_t* dynamic_offsets = nullptr;
        if (args.dynamic_offset_count) {
          offset_bytes = rex::align(offset_bytes, alignof(uint32_t));
          dynamic_offsets = reinterpret_cast<const uint32_t*>(
              reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
          offset_bytes += sizeof(uint32_t) * args.dynamic_offset_count;
        }
        dfn.vkCmdBindDescriptorSets(command_buffer, args.pipeline_bind_point, args.layout,
                                    args.first_set, args.descriptor_set_count, descriptor_sets,
                                    args.dynamic_offset_count, dynamic_offsets);
      } break;

      case Command::kVkBindIndexBuffer: {
        auto& args = *reinterpret_cast<const ArgsVkBindIndexBuffer*>(stream);
        dfn.vkCmdBindIndexBuffer(command_buffer, args.buffer, args.offset, args.index_type);
      } break;

      case Command::kVkBindPipeline: {
        auto& args = *reinterpret_cast<const ArgsVkBindPipeline*>(stream);
        dfn.vkCmdBindPipeline(command_buffer, args.pipeline_bind_point, args.pipeline);
      } break;

      case Command::kVkBindVertexBuffers: {
        auto& args = *reinterpret_cast<const ArgsVkBindVertexBuffers*>(stream);
        size_t offset_bytes = rex::align(sizeof(ArgsVkBindVertexBuffers), alignof(VkBuffer));
        const VkBuffer* buffers = reinterpret_cast<const VkBuffer*>(
            reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
        offset_bytes =
            rex::align(offset_bytes + sizeof(VkBuffer) * args.binding_count, alignof(VkDeviceSize));
        const VkDeviceSize* offsets = reinterpret_cast<const VkDeviceSize*>(
            reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
        dfn.vkCmdBindVertexBuffers(command_buffer, args.first_binding, args.binding_count, buffers,
                                   offsets);
      } break;

      case Command::kVkClearAttachments: {
        auto& args = *reinterpret_cast<const ArgsVkClearAttachments*>(stream);
        size_t offset_bytes =
            rex::align(sizeof(ArgsVkClearAttachments), alignof(VkClearAttachment));
        const VkClearAttachment* attachments = reinterpret_cast<const VkClearAttachment*>(
            reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
        offset_bytes = rex::align(offset_bytes + sizeof(VkClearAttachment) * args.attachment_count,
                                  alignof(VkClearRect));
        const VkClearRect* rects = reinterpret_cast<const VkClearRect*>(
            reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
        dfn.vkCmdClearAttachments(command_buffer, args.attachment_count, attachments,
                                  args.rect_count, rects);
      } break;

      case Command::kVkClearColorImage: {
        auto& args = *reinterpret_cast<const ArgsVkClearColorImage*>(stream);
        dfn.vkCmdClearColorImage(
            command_buffer, args.image, args.image_layout, &args.color, args.range_count,
            reinterpret_cast<const VkImageSubresourceRange*>(
                reinterpret_cast<const uint8_t*>(stream) +
                rex::align(sizeof(ArgsVkClearColorImage), alignof(VkImageSubresourceRange))));
      } break;

      case Command::kVkCopyBuffer: {
        auto& args = *reinterpret_cast<const ArgsVkCopyBuffer*>(stream);
        dfn.vkCmdCopyBuffer(command_buffer, args.src_buffer, args.dst_buffer, args.region_count,
                            reinterpret_cast<const VkBufferCopy*>(
                                reinterpret_cast<const uint8_t*>(stream) +
                                rex::align(sizeof(ArgsVkCopyBuffer), alignof(VkBufferCopy))));
      } break;

      case Command::kVkCopyBufferToImage: {
        auto& args = *reinterpret_cast<const ArgsVkCopyBufferToImage*>(stream);
        dfn.vkCmdCopyBufferToImage(
            command_buffer, args.src_buffer, args.dst_image, args.dst_image_layout,
            args.region_count,
            reinterpret_cast<const VkBufferImageCopy*>(
                reinterpret_cast<const uint8_t*>(stream) +
                rex::align(sizeof(ArgsVkCopyBufferToImage), alignof(VkBufferImageCopy))));
      } break;

      case Command::kVkCopyImageToBuffer: {
        auto& args = *reinterpret_cast<const ArgsVkCopyImageToBuffer*>(stream);
        dfn.vkCmdCopyImageToBuffer(
            command_buffer, args.src_image, args.src_image_layout, args.dst_buffer,
            args.region_count,
            reinterpret_cast<const VkBufferImageCopy*>(
                reinterpret_cast<const uint8_t*>(stream) +
                rex::align(sizeof(ArgsVkCopyImageToBuffer), alignof(VkBufferImageCopy))));
      } break;

      case Command::kVkCopyImage: {
        auto& args = *reinterpret_cast<const ArgsVkCopyImage*>(stream);
        dfn.vkCmdCopyImage(command_buffer, args.src_image, args.src_image_layout, args.dst_image,
                           args.dst_image_layout, args.region_count,
                           reinterpret_cast<const VkImageCopy*>(
                               reinterpret_cast<const uint8_t*>(stream) +
                               rex::align(sizeof(ArgsVkCopyImage), alignof(VkImageCopy))));
      } break;

      case Command::kVkCopyQueryPoolResults: {
        auto& args = *reinterpret_cast<const ArgsVkCopyQueryPoolResults*>(stream);
        dfn.vkCmdCopyQueryPoolResults(command_buffer, args.query_pool, args.first_query,
                                      args.query_count, args.dst_buffer, args.dst_offset,
                                      args.stride, args.flags);
      } break;

      case Command::kVkDispatch: {
        auto& args = *reinterpret_cast<const ArgsVkDispatch*>(stream);
        dfn.vkCmdDispatch(command_buffer, args.group_count_x, args.group_count_y,
                          args.group_count_z);
      } break;

      case Command::kBreadcrumb: {
        const auto* device = vulkan_device_ ? vulkan_device_ : command_processor_->GetVulkanDevice();
        device->EmitBreadcrumb(command_buffer, *reinterpret_cast<const uint32_t*>(stream));
      } break;
      case Command::kSetupBreadcrumb: {
        const auto* device = vulkan_device_ ? vulkan_device_ : command_processor_->GetVulkanDevice();
        device->EmitSetupBreadcrumb(command_buffer, *reinterpret_cast<const uint32_t*>(stream));
      } break;
      case Command::kVkDraw: {
        auto& args = *reinterpret_cast<const ArgsVkDraw*>(stream);
        dfn.vkCmdDraw(command_buffer, args.vertex_count, args.instance_count, args.first_vertex,
                      args.first_instance);
      } break;

      case Command::kVkDrawIndexed: {
        auto& args = *reinterpret_cast<const ArgsVkDrawIndexed*>(stream);
        dfn.vkCmdDrawIndexed(command_buffer, args.index_count, args.instance_count,
                             args.first_index, args.vertex_offset, args.first_instance);
      } break;

      case Command::kVkEndQuery: {
        auto& args = *reinterpret_cast<const ArgsVkEndQuery*>(stream);
        dfn.vkCmdEndQuery(command_buffer, args.query_pool, args.query);
      } break;

      case Command::kVkEndRenderPass:
        dfn.vkCmdEndRenderPass(command_buffer);
        break;

      case Command::kVkBeginRendering: {
        auto& args = *reinterpret_cast<const ArgsVkBeginRendering*>(stream);
        size_t offset_bytes =
            rex::align(sizeof(ArgsVkBeginRendering), alignof(VkRenderingAttachmentInfo));
        const VkRenderingAttachmentInfo* color_attachments =
            args.color_attachment_count
                ? reinterpret_cast<const VkRenderingAttachmentInfo*>(
                      reinterpret_cast<const uint8_t*>(stream) + offset_bytes)
                : nullptr;
        offset_bytes += sizeof(VkRenderingAttachmentInfo) * args.color_attachment_count;
        const VkRenderingAttachmentInfo* depth_attachment =
            args.has_depth_attachment ? reinterpret_cast<const VkRenderingAttachmentInfo*>(
                                            reinterpret_cast<const uint8_t*>(stream) + offset_bytes)
                                      : nullptr;
        if (args.has_depth_attachment) {
          offset_bytes += sizeof(VkRenderingAttachmentInfo);
        }
        const VkRenderingAttachmentInfo* stencil_attachment =
            args.has_stencil_attachment
                ? reinterpret_cast<const VkRenderingAttachmentInfo*>(
                      reinterpret_cast<const uint8_t*>(stream) + offset_bytes)
                : nullptr;
        VkRenderingInfo rendering_info = {};
        rendering_info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        rendering_info.flags = args.flags;
        rendering_info.renderArea = args.render_area;
        if (tight_render_area_) {
          // Attachments cleared when it begins or resolved when it ends keep
          // the whole area.
          bool whole = false;
          auto check = [&whole](const VkRenderingAttachmentInfo* attachment) {
            if (attachment && (attachment->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ||
                               attachment->resolveMode != VK_RESOLVE_MODE_NONE)) {
              whole = true;
            }
          };
          for (uint32_t i = 0; i < args.color_attachment_count; ++i) {
            check(color_attachments + i);
          }
          check(depth_attachment);
          check(stencil_attachment);
          if (!whole) {
            rendering_info.renderArea = PassRenderArea(
                stream + header.arguments_size_elements,
                stream_remaining - header.arguments_size_elements, args.render_area,
                tight_scissor_, tight_has_scissor_);
          }
        }
        rendering_info.layerCount = args.layer_count;
        rendering_info.viewMask = args.view_mask;
        rendering_info.colorAttachmentCount = args.color_attachment_count;
        rendering_info.pColorAttachments = color_attachments;
        rendering_info.pDepthAttachment = depth_attachment;
        rendering_info.pStencilAttachment = stencil_attachment;
        dfn.vkCmdBeginRendering(command_buffer, &rendering_info);
      } break;

      case Command::kVkEndRendering:
        dfn.vkCmdEndRendering(command_buffer);
        break;

      case Command::kVkPipelineBarrier: {
        if (merge_barriers_ &&
            MergeBarriersAt(command_buffer, stream, stream_remaining, hoisted_stream)) {
          // stream is past the last barrier merged.
          continue;
        }
        auto& args = *reinterpret_cast<const ArgsVkPipelineBarrier*>(stream);
        const BarrierArrays arrays = GetBarrierArrays(args);
        size_t barrier_offset_bytes = arrays.end_offset_bytes;
        const VkMemoryBarrier* memory_barriers = arrays.memory;
        const VkBufferMemoryBarrier* buffer_memory_barriers = arrays.buffer;
        const VkImageMemoryBarrier* image_memory_barriers = arrays.image;
        if (args.sample_locations_info_count) {
          image_barriers_with_sample_locations_.assign(
              image_memory_barriers, image_memory_barriers + args.image_memory_barrier_count);
          barrier_sample_locations_.resize(args.sample_locations_info_count);
          for (uint32_t i = 0; i < args.sample_locations_info_count; ++i) {
            barrier_offset_bytes =
                rex::align(barrier_offset_bytes, alignof(ArgsSampleLocationsInfo));
            const auto& locations_args = *reinterpret_cast<const ArgsSampleLocationsInfo*>(
                reinterpret_cast<const uint8_t*>(stream) + barrier_offset_bytes);
            barrier_offset_bytes += sizeof(ArgsSampleLocationsInfo);
            barrier_offset_bytes = rex::align(barrier_offset_bytes, alignof(VkSampleLocationEXT));
            auto& info = barrier_sample_locations_[i];
            info.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT;
            info.pNext = nullptr;
            info.sampleLocationsPerPixel = locations_args.samples_per_pixel;
            info.sampleLocationGridSize = locations_args.grid_size;
            info.sampleLocationsCount = locations_args.count;
            info.pSampleLocations = reinterpret_cast<const VkSampleLocationEXT*>(
                reinterpret_cast<const uint8_t*>(stream) + barrier_offset_bytes);
            barrier_offset_bytes += sizeof(VkSampleLocationEXT) * locations_args.count;
            image_barriers_with_sample_locations_[locations_args.image_memory_barrier_index].pNext =
                &info;
          }
          image_memory_barriers = image_barriers_with_sample_locations_.data();
        }
        dfn.vkCmdPipelineBarrier(command_buffer, args.src_stage_mask, args.dst_stage_mask,
                                 args.dependency_flags, args.memory_barrier_count, memory_barriers,
                                 args.buffer_memory_barrier_count, buffer_memory_barriers,
                                 args.image_memory_barrier_count, image_memory_barriers);
      } break;

      case Command::kVkPushConstants: {
        auto& args = *reinterpret_cast<const ArgsVkPushConstants*>(stream);
        dfn.vkCmdPushConstants(
            command_buffer, args.layout, args.stage_flags, args.offset, args.size,
            reinterpret_cast<const uint8_t*>(stream) + sizeof(ArgsVkPushConstants));
      } break;

      case Command::kVkResetQueryPool: {
        auto& args = *reinterpret_cast<const ArgsVkResetQueryPool*>(stream);
        dfn.vkCmdResetQueryPool(command_buffer, args.query_pool, args.first_query,
                                args.query_count);
      } break;

      case Command::kVkBeginConditionalRenderingEXT: {
        auto& args = *reinterpret_cast<const ArgsVkBeginConditionalRenderingEXT*>(stream);
        VkConditionalRenderingBeginInfoEXT begin_info;
        begin_info.sType = VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT;
        begin_info.pNext = nullptr;
        begin_info.buffer = args.buffer;
        begin_info.offset = args.offset;
        begin_info.flags = args.flags;
        dfn.vkCmdBeginConditionalRenderingEXT(command_buffer, &begin_info);
      } break;

      case Command::kVkEndConditionalRenderingEXT: {
        dfn.vkCmdEndConditionalRenderingEXT(command_buffer);
      } break;

      case Command::kVkFillBuffer: {
        auto& args = *reinterpret_cast<const ArgsVkFillBuffer*>(stream);
        dfn.vkCmdFillBuffer(command_buffer, args.dst_buffer, args.dst_offset, args.size, args.data);
      } break;

      case Command::kVkSetBlendConstants: {
        auto& args = *reinterpret_cast<const ArgsVkSetBlendConstants*>(stream);
        dfn.vkCmdSetBlendConstants(command_buffer, args.blend_constants);
      } break;

      case Command::kVkSetDepthBias: {
        auto& args = *reinterpret_cast<const ArgsVkSetDepthBias*>(stream);
        dfn.vkCmdSetDepthBias(command_buffer, args.depth_bias_constant_factor,
                              args.depth_bias_clamp, args.depth_bias_slope_factor);
      } break;

      case Command::kVkSetDepthBias2EXT: {
        auto& args = *reinterpret_cast<const ArgsVkSetDepthBias2EXT*>(stream);
        VkDepthBiasRepresentationInfoEXT representation_info = {};
        representation_info.sType = VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT;
        representation_info.depthBiasRepresentation = args.depth_bias_representation;
        representation_info.depthBiasExact = args.depth_bias_exact;
        VkDepthBiasInfoEXT depth_bias_info = {};
        depth_bias_info.sType = VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT;
        depth_bias_info.pNext = &representation_info;
        depth_bias_info.depthBiasConstantFactor = args.depth_bias_constant_factor;
        depth_bias_info.depthBiasClamp = args.depth_bias_clamp;
        depth_bias_info.depthBiasSlopeFactor = args.depth_bias_slope_factor;
        dfn.vkCmdSetDepthBias2EXT(command_buffer, &depth_bias_info);
      } break;

      case Command::kVkSetScissor: {
        auto& args = *reinterpret_cast<const ArgsVkSetScissor*>(stream);
        const VkRect2D* rects = reinterpret_cast<const VkRect2D*>(
            reinterpret_cast<const uint8_t*>(stream) +
            rex::align(sizeof(ArgsVkSetScissor), alignof(VkRect2D)));
        dfn.vkCmdSetScissor(command_buffer, args.first_scissor, args.scissor_count, rects);
        if (args.first_scissor == 0 && args.scissor_count >= 1) {
          tight_scissor_ = rects[0];
          tight_has_scissor_ = true;
        }
      } break;

      case Command::kVkSetStencilCompareMask: {
        auto& args = *reinterpret_cast<const ArgsSetStencilMaskReference*>(stream);
        dfn.vkCmdSetStencilCompareMask(command_buffer, args.face_mask, args.mask_reference);
      } break;

      case Command::kVkSetStencilReference: {
        auto& args = *reinterpret_cast<const ArgsSetStencilMaskReference*>(stream);
        dfn.vkCmdSetStencilReference(command_buffer, args.face_mask, args.mask_reference);
      } break;

      case Command::kVkSetStencilWriteMask: {
        auto& args = *reinterpret_cast<const ArgsSetStencilMaskReference*>(stream);
        dfn.vkCmdSetStencilWriteMask(command_buffer, args.face_mask, args.mask_reference);
      } break;

      case Command::kVkSetViewport: {
        auto& args = *reinterpret_cast<const ArgsVkSetViewport*>(stream);
        dfn.vkCmdSetViewport(command_buffer, args.first_viewport, args.viewport_count,
                             reinterpret_cast<const VkViewport*>(
                                 reinterpret_cast<const uint8_t*>(stream) +
                                 rex::align(sizeof(ArgsVkSetViewport), alignof(VkViewport))));
      } break;

      case Command::kVkWriteTimestamp: {
        auto& args = *reinterpret_cast<const ArgsVkWriteTimestamp*>(stream);
        dfn.vkCmdWriteTimestamp(command_buffer, args.pipeline_stage, args.query_pool, args.query);
      } break;

      case Command::kVkClearDepthStencilImage: {
        auto& args = *reinterpret_cast<const ArgsVkClearDepthStencilImage*>(stream);
        dfn.vkCmdClearDepthStencilImage(
            command_buffer, args.image, args.image_layout, &args.depth_stencil, args.range_count,
            reinterpret_cast<const VkImageSubresourceRange*>(
                reinterpret_cast<const uint8_t*>(stream) +
                rex::align(sizeof(ArgsVkClearDepthStencilImage),
                           alignof(VkImageSubresourceRange))));
      } break;

      case Command::kVkResolveImage: {
        auto& args = *reinterpret_cast<const ArgsVkResolveImage*>(stream);
        dfn.vkCmdResolveImage(command_buffer, args.src_image, args.src_image_layout,
                              args.dst_image, args.dst_image_layout, args.region_count,
                              reinterpret_cast<const VkImageResolve*>(
                                  reinterpret_cast<const uint8_t*>(stream) +
                                  rex::align(sizeof(ArgsVkResolveImage), alignof(VkImageResolve))));
      } break;

      case Command::kVkBlitImage: {
        auto& args = *reinterpret_cast<const ArgsVkBlitImage*>(stream);
        dfn.vkCmdBlitImage(command_buffer, args.src_image, args.src_image_layout, args.dst_image,
                           args.dst_image_layout, args.region_count,
                           reinterpret_cast<const VkImageBlit*>(
                               reinterpret_cast<const uint8_t*>(stream) +
                               rex::align(sizeof(ArgsVkBlitImage), alignof(VkImageBlit))),
                           args.filter);
      } break;

      case Command::kVkUpdateBuffer: {
        auto& args = *reinterpret_cast<const ArgsVkUpdateBuffer*>(stream);
        dfn.vkCmdUpdateBuffer(command_buffer, args.dst_buffer, args.dst_offset, args.data_size,
                              reinterpret_cast<const uint8_t*>(stream) +
                                  sizeof(ArgsVkUpdateBuffer));
      } break;

      case Command::kVkPushDescriptorSetKHR: {
        auto& args = *reinterpret_cast<const ArgsVkPushDescriptorSetKHR*>(stream);
        const uint8_t* args_bytes = reinterpret_cast<const uint8_t*>(stream);
        size_t offset_bytes = sizeof(ArgsVkPushDescriptorSetKHR);
        push_descriptor_writes_.resize(args.descriptor_write_count);
        for (uint32_t i = 0; i < args.descriptor_write_count; ++i) {
          offset_bytes = rex::align(offset_bytes, alignof(ArgsPushDescriptorWrite));
          const auto& write_args =
              *reinterpret_cast<const ArgsPushDescriptorWrite*>(args_bytes + offset_bytes);
          offset_bytes += sizeof(ArgsPushDescriptorWrite);
          offset_bytes = rex::align(offset_bytes, alignof(uintmax_t));
          VkWriteDescriptorSet& write = push_descriptor_writes_[i];
          write = {};
          write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
          write.dstBinding = write_args.dst_binding;
          write.dstArrayElement = write_args.dst_array_element;
          write.descriptorCount = write_args.descriptor_count;
          write.descriptorType = write_args.descriptor_type;
          const void* infos = args_bytes + offset_bytes;
          switch (write_args.info) {
            case PushDescriptorInfo::kImage:
              write.pImageInfo = static_cast<const VkDescriptorImageInfo*>(infos);
              break;
            case PushDescriptorInfo::kBuffer:
              write.pBufferInfo = static_cast<const VkDescriptorBufferInfo*>(infos);
              break;
            case PushDescriptorInfo::kTexelBufferView:
              write.pTexelBufferView = static_cast<const VkBufferView*>(infos);
              break;
          }
          offset_bytes += GetPushDescriptorInfoSize(write_args.info) * write_args.descriptor_count;
        }
        dfn.vkCmdPushDescriptorSetKHR(command_buffer, args.pipeline_bind_point, args.layout,
                                      args.set, args.descriptor_write_count,
                                      push_descriptor_writes_.data());
      } break;

      case Command::kExternal: {
        auto& args = *reinterpret_cast<const ArgsExternal*>(stream);
        args.callback(command_buffer, reinterpret_cast<const uint8_t*>(stream) + sizeof(ArgsExternal),
                      args.user);
      } break;

      case Command::kVkBeginDebugUtilsLabelEXT: {
        const auto* device =
            vulkan_device_ ? vulkan_device_ : command_processor_->GetVulkanDevice();
        const auto& ifn = device->vulkan_instance()->functions();
        // Only with the end (a pair, or neither).
        const auto begin_label =
            ifn.vkCmdEndDebugUtilsLabelEXT ? ifn.vkCmdBeginDebugUtilsLabelEXT : nullptr;
        if (begin_label) {
          auto& args = *reinterpret_cast<const ArgsVkBeginDebugUtilsLabelEXT*>(stream);
          VkDebugUtilsLabelEXT label = {};
          label.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
          label.pLabelName =
              reinterpret_cast<const char*>(stream) + sizeof(ArgsVkBeginDebugUtilsLabelEXT);
          std::memcpy(label.color, args.color, sizeof(label.color));
          begin_label(command_buffer, &label);
        }
      } break;

      case Command::kVkEndDebugUtilsLabelEXT: {
        const auto* device =
            vulkan_device_ ? vulkan_device_ : command_processor_->GetVulkanDevice();
        const auto& ifn = device->vulkan_instance()->functions();
        if (ifn.vkCmdBeginDebugUtilsLabelEXT && ifn.vkCmdEndDebugUtilsLabelEXT) {
          ifn.vkCmdEndDebugUtilsLabelEXT(command_buffer);
        }
      } break;

      case Command::kHoistedCommands: {
        auto& args = *reinterpret_cast<const ArgsHoistedCommands*>(stream);
        if (args.end > args.begin) {
          ExecuteStream(command_buffer, hoisted_stream + args.begin, args.end - args.begin,
                        hoisted_stream);
        }
      } break;

      default:
        assert_unhandled_case(header.command);
        break;
    }

    stream += header.arguments_size_elements;
    stream_remaining -= header.arguments_size_elements;
  }
}

void DeferredCommandBuffer::CmdVkPipelineBarrier(
    VkPipelineStageFlags src_stage_mask, VkPipelineStageFlags dst_stage_mask,
    VkDependencyFlags dependency_flags, uint32_t memory_barrier_count,
    const VkMemoryBarrier* memory_barriers, uint32_t buffer_memory_barrier_count,
    const VkBufferMemoryBarrier* buffer_memory_barriers, uint32_t image_memory_barrier_count,
    const VkImageMemoryBarrier* image_memory_barriers) {
  size_t arguments_size = sizeof(ArgsVkPipelineBarrier);
  size_t memory_barriers_offset = 0;
  if (memory_barrier_count) {
    arguments_size = rex::align(arguments_size, alignof(VkMemoryBarrier));
    memory_barriers_offset = arguments_size;
    arguments_size += sizeof(VkMemoryBarrier) * memory_barrier_count;
  }
  size_t buffer_memory_barriers_offset = 0;
  if (buffer_memory_barrier_count) {
    arguments_size = rex::align(arguments_size, alignof(VkBufferMemoryBarrier));
    buffer_memory_barriers_offset = arguments_size;
    arguments_size += sizeof(VkBufferMemoryBarrier) * buffer_memory_barrier_count;
  }
  size_t image_memory_barriers_offset = 0;
  if (image_memory_barrier_count) {
    arguments_size = rex::align(arguments_size, alignof(VkImageMemoryBarrier));
    image_memory_barriers_offset = arguments_size;
    arguments_size += sizeof(VkImageMemoryBarrier) * image_memory_barrier_count;
  }
  size_t sample_locations_offset = arguments_size;
  uint32_t sample_locations_info_count = 0;
  for (uint32_t i = 0; i < image_memory_barrier_count; ++i) {
    const auto* info = static_cast<const VkSampleLocationsInfoEXT*>(image_memory_barriers[i].pNext);
    if (!info) {
      continue;
    }
    assert_true(info->sType == VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT);
    assert_null(info->pNext);
    ++sample_locations_info_count;
    arguments_size = rex::align(arguments_size, alignof(ArgsSampleLocationsInfo));
    arguments_size += sizeof(ArgsSampleLocationsInfo);
    arguments_size = rex::align(arguments_size, alignof(VkSampleLocationEXT));
    arguments_size += sizeof(VkSampleLocationEXT) * info->sampleLocationsCount;
  }
  uint8_t* args_ptr =
      reinterpret_cast<uint8_t*>(WriteCommand(Command::kVkPipelineBarrier, arguments_size));
  auto& args = *reinterpret_cast<ArgsVkPipelineBarrier*>(args_ptr);
  args.src_stage_mask = src_stage_mask;
  args.dst_stage_mask = dst_stage_mask;
  args.dependency_flags = dependency_flags;
  args.memory_barrier_count = memory_barrier_count;
  args.buffer_memory_barrier_count = buffer_memory_barrier_count;
  args.image_memory_barrier_count = image_memory_barrier_count;
  args.sample_locations_info_count = sample_locations_info_count;
  if (memory_barrier_count) {
    std::memcpy(args_ptr + memory_barriers_offset, memory_barriers,
                sizeof(VkMemoryBarrier) * memory_barrier_count);
  }
  if (buffer_memory_barrier_count) {
    std::memcpy(args_ptr + buffer_memory_barriers_offset, buffer_memory_barriers,
                sizeof(VkBufferMemoryBarrier) * buffer_memory_barrier_count);
  }
  if (image_memory_barrier_count) {
    std::memcpy(args_ptr + image_memory_barriers_offset, image_memory_barriers,
                sizeof(VkImageMemoryBarrier) * image_memory_barrier_count);
  }
  for (uint32_t i = 0; i < image_memory_barrier_count; ++i) {
    const auto* info = static_cast<const VkSampleLocationsInfoEXT*>(image_memory_barriers[i].pNext);
    if (!info) {
      continue;
    }
    reinterpret_cast<VkImageMemoryBarrier*>(args_ptr + image_memory_barriers_offset)[i].pNext =
        nullptr;
    sample_locations_offset = rex::align(sample_locations_offset, alignof(ArgsSampleLocationsInfo));
    auto& locations_args =
        *reinterpret_cast<ArgsSampleLocationsInfo*>(args_ptr + sample_locations_offset);
    locations_args.image_memory_barrier_index = i;
    locations_args.samples_per_pixel = info->sampleLocationsPerPixel;
    locations_args.grid_size = info->sampleLocationGridSize;
    locations_args.count = info->sampleLocationsCount;
    sample_locations_offset += sizeof(ArgsSampleLocationsInfo);
    sample_locations_offset = rex::align(sample_locations_offset, alignof(VkSampleLocationEXT));
    std::memcpy(args_ptr + sample_locations_offset, info->pSampleLocations,
                sizeof(VkSampleLocationEXT) * info->sampleLocationsCount);
    sample_locations_offset += sizeof(VkSampleLocationEXT) * info->sampleLocationsCount;
  }
}

DeferredCommandBuffer::PushDescriptorInfo DeferredCommandBuffer::GetPushDescriptorInfo(
    VkDescriptorType type) {
  switch (type) {
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      return PushDescriptorInfo::kTexelBufferView;
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
      return PushDescriptorInfo::kBuffer;
    default:
      // Samplers, images, combined image samplers, input attachments.
      return PushDescriptorInfo::kImage;
  }
}

size_t DeferredCommandBuffer::GetPushDescriptorInfoSize(PushDescriptorInfo info) {
  switch (info) {
    case PushDescriptorInfo::kBuffer:
      return sizeof(VkDescriptorBufferInfo);
    case PushDescriptorInfo::kTexelBufferView:
      return sizeof(VkBufferView);
    default:
      return sizeof(VkDescriptorImageInfo);
  }
}

void DeferredCommandBuffer::CmdVkPushDescriptorSetKHR(
    VkPipelineBindPoint pipeline_bind_point, VkPipelineLayout layout, uint32_t set,
    uint32_t descriptor_write_count, const VkWriteDescriptorSet* descriptor_writes) {
  size_t arguments_size = sizeof(ArgsVkPushDescriptorSetKHR);
  for (uint32_t i = 0; i < descriptor_write_count; ++i) {
    const VkWriteDescriptorSet& write = descriptor_writes[i];
    assert_null(write.pNext);
    arguments_size = rex::align(arguments_size, alignof(ArgsPushDescriptorWrite));
    arguments_size += sizeof(ArgsPushDescriptorWrite);
    arguments_size = rex::align(arguments_size, alignof(uintmax_t));
    arguments_size +=
        GetPushDescriptorInfoSize(GetPushDescriptorInfo(write.descriptorType)) *
        write.descriptorCount;
  }
  uint8_t* args_ptr =
      reinterpret_cast<uint8_t*>(WriteCommand(Command::kVkPushDescriptorSetKHR, arguments_size));
  auto& args = *reinterpret_cast<ArgsVkPushDescriptorSetKHR*>(args_ptr);
  args.pipeline_bind_point = pipeline_bind_point;
  args.layout = layout;
  args.set = set;
  args.descriptor_write_count = descriptor_write_count;
  size_t offset_bytes = sizeof(ArgsVkPushDescriptorSetKHR);
  for (uint32_t i = 0; i < descriptor_write_count; ++i) {
    const VkWriteDescriptorSet& write = descriptor_writes[i];
    offset_bytes = rex::align(offset_bytes, alignof(ArgsPushDescriptorWrite));
    auto& write_args = *reinterpret_cast<ArgsPushDescriptorWrite*>(args_ptr + offset_bytes);
    write_args.dst_binding = write.dstBinding;
    write_args.dst_array_element = write.dstArrayElement;
    write_args.descriptor_count = write.descriptorCount;
    write_args.descriptor_type = write.descriptorType;
    write_args.info = GetPushDescriptorInfo(write.descriptorType);
    offset_bytes += sizeof(ArgsPushDescriptorWrite);
    offset_bytes = rex::align(offset_bytes, alignof(uintmax_t));
    const size_t infos_size =
        GetPushDescriptorInfoSize(write_args.info) * write.descriptorCount;
    const void* infos = nullptr;
    switch (write_args.info) {
      case PushDescriptorInfo::kImage:
        infos = write.pImageInfo;
        break;
      case PushDescriptorInfo::kBuffer:
        infos = write.pBufferInfo;
        break;
      case PushDescriptorInfo::kTexelBufferView:
        infos = write.pTexelBufferView;
        break;
    }
    if (infos_size) {
      std::memcpy(args_ptr + offset_bytes, infos, infos_size);
    }
    offset_bytes += infos_size;
  }
}

void DeferredCommandBuffer::CmdVkBeginRendering(const VkRenderingInfo* rendering_info) {
  assert_null(rendering_info->pNext);

  size_t arguments_size =
      rex::align(sizeof(ArgsVkBeginRendering), alignof(VkRenderingAttachmentInfo));
  size_t color_attachments_offset = arguments_size;
  arguments_size += sizeof(VkRenderingAttachmentInfo) * rendering_info->colorAttachmentCount;
  size_t depth_attachment_offset = arguments_size;
  if (rendering_info->pDepthAttachment) {
    arguments_size += sizeof(VkRenderingAttachmentInfo);
  }
  size_t stencil_attachment_offset = arguments_size;
  if (rendering_info->pStencilAttachment) {
    arguments_size += sizeof(VkRenderingAttachmentInfo);
  }

  uint8_t* args_ptr =
      reinterpret_cast<uint8_t*>(WriteCommand(Command::kVkBeginRendering, arguments_size));
  auto& args = *reinterpret_cast<ArgsVkBeginRendering*>(args_ptr);
  args.flags = rendering_info->flags;
  args.render_area = rendering_info->renderArea;
  args.layer_count = rendering_info->layerCount;
  args.view_mask = rendering_info->viewMask;
  args.color_attachment_count = rendering_info->colorAttachmentCount;
  args.has_depth_attachment = rendering_info->pDepthAttachment != nullptr;
  args.has_stencil_attachment = rendering_info->pStencilAttachment != nullptr;

  if (rendering_info->colorAttachmentCount) {
    std::memcpy(args_ptr + color_attachments_offset, rendering_info->pColorAttachments,
                sizeof(VkRenderingAttachmentInfo) * rendering_info->colorAttachmentCount);
  }
  if (rendering_info->pDepthAttachment) {
    std::memcpy(args_ptr + depth_attachment_offset, rendering_info->pDepthAttachment,
                sizeof(VkRenderingAttachmentInfo));
  }
  if (rendering_info->pStencilAttachment) {
    std::memcpy(args_ptr + stencil_attachment_offset, rendering_info->pStencilAttachment,
                sizeof(VkRenderingAttachmentInfo));
  }
}

void DeferredCommandBuffer::CountBreadcrumbWork(Command command) {
  uint16_t* counter = nullptr;
  switch (command) {
    case Command::kVkBeginRenderPass:
    case Command::kVkBeginRendering:
      counter = &breadcrumb_work_.render_passes;
      break;
    case Command::kVkDraw:
    case Command::kVkDrawIndexed:
      counter = &breadcrumb_work_.draws;
      break;
    case Command::kVkDispatch:
    case Command::kExternal:
      counter = &breadcrumb_work_.dispatches;
      break;
    case Command::kVkPipelineBarrier:
      counter = &breadcrumb_work_.barriers;
      break;
    case Command::kVkCopyBuffer:
    case Command::kVkCopyBufferToImage:
    case Command::kVkCopyImage:
    case Command::kVkCopyImageToBuffer:
    case Command::kVkCopyQueryPoolResults:
    case Command::kVkBlitImage:
    case Command::kVkResolveImage:
    case Command::kVkClearColorImage:
    case Command::kVkClearDepthStencilImage:
    case Command::kVkFillBuffer:
    case Command::kVkUpdateBuffer:
      counter = &breadcrumb_work_.copies;
      break;
    case Command::kVkClearAttachments:
      counter = &breadcrumb_work_.clears;
      break;
    case Command::kVkBeginQuery:
      counter = &breadcrumb_work_.queries;
      break;
    case Command::kVkBeginConditionalRenderingEXT:
      counter = &breadcrumb_work_.conditional;
      break;
    default:
      return;
  }
  if (*counter != UINT16_MAX) {
    ++*counter;
  }
}

void* DeferredCommandBuffer::WriteCommand(Command command, size_t arguments_size_bytes) {
  if (count_breadcrumb_work_ && write_stream_ == &command_stream_) {
    CountBreadcrumbWork(command);
  }
  size_t arguments_size_elements =
      (arguments_size_bytes + sizeof(uintmax_t) - 1) / sizeof(uintmax_t);
  CommandStream& stream = *write_stream_;
  size_t offset = stream.size();
  stream.resize(offset + kCommandHeaderSizeElements + arguments_size_elements);
  CommandHeader& header = *reinterpret_cast<CommandHeader*>(stream.data() + offset);
  header.command = command;
  header.arguments_size_elements = uint32_t(arguments_size_elements);
  return stream.data() + (offset + kCommandHeaderSizeElements);
}

}  // namespace rex::graphics::vulkan
