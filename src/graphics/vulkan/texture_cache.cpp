/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <utility>

#include <rex/assert.h>
#include <rex/bit.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/pipeline/texture/replacement.h>
#include <rex/graphics/pipeline/texture/util.h>
#include <rex/graphics/vulkan/command_processor.h>
#include <rex/graphics/vulkan/deferred_command_buffer.h>
#include <rex/graphics/vulkan/texture_cache.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/ui/vulkan/mem_alloc.h>
#include <rex/ui/vulkan/ui_samplers.h>
#include <rex/ui/vulkan/util.h>

#include "device_memory.h"

REXCVAR_DEFINE_BOOL(non_seamless_cube_map, false, "GPU", "Use non-seamless cube map sampling");

// Idea from the WWE 2K14 recomp project (vulkan_texture_load_direct, session
// 7c): every reload of a texture resolved at a resolution scale untiles into
// the shared scratch buffer, copies that into the image, and has a barrier
// between the two.
REXCVAR_DEFINE_BOOL(vulkan_texture_load_direct, false, "GPU/Vulkan",
                    "At a resolution scale, load single-level 32bpb and 64bpb textures that "
                    "resolves wrote straight into their image from the load shader, without the "
                    "scratch buffer and the copy. Their images get the storage usage, which can "
                    "cost texture compression on some GPUs")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_INT32(vulkan_texture_load_direct_verify, 0, "GPU/Vulkan",
                     "With vulkan_texture_load_direct: for up to this many direct loads a frame, "
                     "also load through the scratch buffer (the picture shows that one) and "
                     "compare the two byte for byte once the GPU is done, logging differences. "
                     "Diagnostic: costs GPU time and memory")
    .range(0, 64)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace rex::graphics::vulkan {

// Generated with `xb buildshaders`.
namespace shaders {
#include "../shaders/vulkan_spirv/texture_load_128bpb_cs.h"
#include "../shaders/vulkan_spirv/texture_load_128bpb_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_16bpb_cs.h"
#include "../shaders/vulkan_spirv/texture_load_16bpb_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_32bpb_cs.h"
#include "../shaders/vulkan_spirv/texture_load_32bpb_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_32bpb_scaled_direct_cs.h"
#include "../shaders/vulkan_spirv/texture_load_64bpb_cs.h"
#include "../shaders/vulkan_spirv/texture_load_64bpb_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_64bpb_scaled_direct_cs.h"
#include "../shaders/vulkan_spirv/texture_load_8bpb_cs.h"
#include "../shaders/vulkan_spirv/texture_load_8bpb_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_bgrg8_rgb8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_ctx1_cs.h"
#include "../shaders/vulkan_spirv/texture_load_depth_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_depth_float_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_depth_unorm_cs.h"
#include "../shaders/vulkan_spirv/texture_load_depth_unorm_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxn_rg8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxt1_rgba8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxt3_rgba8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxt3a_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxt3aas1111_argb4_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxt5_rgba8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_dxt5a_r8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_gbgr8_rgb8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r10g11b11_rgba16_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r10g11b11_rgba16_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r10g11b11_rgba16_snorm_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r10g11b11_rgba16_snorm_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r11g11b10_rgba16_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r11g11b10_rgba16_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r11g11b10_rgba16_snorm_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r11g11b10_rgba16_snorm_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r16_snorm_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r16_snorm_float_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r16_unorm_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r16_unorm_float_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r4g4b4a4_a4r4g4b4_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r4g4b4a4_a4r4g4b4_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r4g4b4a4_rgba8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r4g4b4a4_rgba8_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g5b5a1_b5g5r5a1_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g5b5a1_b5g5r5a1_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g5b6_b5g6r5_swizzle_rbga_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g5b6_b5g6r5_swizzle_rbga_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g6b5_b5g6r5_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g6b5_b5g6r5_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g6b5_rgba8_cs.h"
#include "../shaders/vulkan_spirv/texture_load_r5g6b5_rgba8_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rg16_snorm_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rg16_snorm_float_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rg16_unorm_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rg16_unorm_float_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rgba16_snorm_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rgba16_snorm_float_scaled_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rgba16_unorm_float_cs.h"
#include "../shaders/vulkan_spirv/texture_load_rgba16_unorm_float_scaled_cs.h"
}  // namespace shaders

namespace {

// Keep invalid fetch constant texture reads aligned with D3D12 null SRV
// descriptors, which force all sampled channels to 0.
constexpr VkFormat kInvalidTextureFetchFallbackFormat = VK_FORMAT_R8G8B8A8_UNORM;
const VkClearColorValue kInvalidTextureFetchFallbackColor = {{0.0f, 0.0f, 0.0f, 0.0f}};

// A texture's image and memory. On integrated GPUs with a small carve-out
// (device_memory.h) the free room of the allocator's device-local blocks first,
// then a device-local heap while its use stays under its share of the budget,
// else system memory; elsewhere as before (VMA prefers device-local memory and
// tries the other types when that fails).
VkResult CreateTextureImage(VmaAllocator allocator, const VkImageCreateInfo& info, VkImage& image,
                            VmaAllocation& allocation) {
  VmaAllocationCreateInfo create_info = {};
  create_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  device_memory::State& state = device_memory::Get();
  if (!state.active()) {
    return vmaCreateImage(allocator, &info, &create_info, &image, &allocation, nullptr);
  }
  const uint32_t device_local_types = state.layout().device_local_types;
  create_info.flags = VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT;
  create_info.memoryTypeBits = device_local_types;
  if (vmaCreateImage(allocator, &info, &create_info, &image, &allocation, nullptr) == VK_SUCCESS) {
    return VK_SUCCESS;
  }
  create_info.flags = 0;
  // About the size: 4 bytes per texel (more than the compressed formats take),
  // a third more for the mips.
  uint64_t size =
      uint64_t(info.extent.width) * info.extent.height * info.extent.depth * info.arrayLayers * 4;
  if (info.mipLevels > 1) {
    size += size / 3;
  }
  const device_memory::placement::Order order =
      state.Choose(device_memory::Use::kTexture, ~uint32_t(0), size, true);
  VkResult result = VK_ERROR_FEATURE_NOT_PRESENT;
  for (uint32_t i = 0; i < order.count; ++i) {
    create_info.memoryTypeBits = order.masks[i];
    create_info.usage = (order.masks[i] & device_local_types) ? VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE
                                                              : VMA_MEMORY_USAGE_UNKNOWN;
    result = vmaCreateImage(allocator, &info, &create_info, &image, &allocation, nullptr);
    if (result == VK_SUCCESS) {
      break;
    }
  }
  return result;
}

}  // namespace

static_assert(VK_FORMAT_UNDEFINED == VkFormat(0),
              "Assuming that skipping a VkFormat in an initializer results in "
              "VK_FORMAT_UNDEFINED");
const VulkanTextureCache::HostFormatPair VulkanTextureCache::kBestHostFormats[64] = {
    // k_1_REVERSE
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR},
    // k_1
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR},
    // k_8
    {{kLoadShaderIndex8bpb, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndex8bpb, VK_FORMAT_R8_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR,
     true},
    // k_1_5_5_5
    // Red and blue swapped in the load shader for simplicity.
    {{kLoadShaderIndexR5G5B5A1ToB5G5R5A1, VK_FORMAT_A1R5G5B5_UNORM_PACK16},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_5_6_5
    // Red and blue swapped in the load shader for simplicity.
    {{kLoadShaderIndexR5G6B5ToB5G6R5, VK_FORMAT_R5G6B5_UNORM_PACK16},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBR},
    // k_6_5_5
    // On the host, green bits in blue, blue bits in green.
    {{kLoadShaderIndexR5G5B6ToB5G6R5WithRBGASwizzle, VK_FORMAT_R5G6B5_UNORM_PACK16},
     {kLoadShaderIndexUnknown},
     XE_GPU_MAKE_TEXTURE_SWIZZLE(R, B, G, R)},
    // k_8_8_8_8
    {{kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_UNORM},
     {kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA,
     true},
    // k_2_10_10_10
    // Signed 2_10_10_10 is unsupported on D3D12, keep Vulkan behavior aligned.
    {{kLoadShaderIndex32bpb, VK_FORMAT_A2B10G10R10_UNORM_PACK32},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_8_A
    {{kLoadShaderIndex8bpb, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndex8bpb, VK_FORMAT_R8_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR,
     true},
    // k_8_B
    {{kLoadShaderIndex8bpb, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndex8bpb, VK_FORMAT_R8_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR,
     true},
    // k_8_8
    {{kLoadShaderIndex16bpb, VK_FORMAT_R8G8_UNORM},
     {kLoadShaderIndex16bpb, VK_FORMAT_R8G8_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGRG,
     true},
    // k_Cr_Y1_Cb_Y0_REP
    // VK_FORMAT_G8B8G8R8_422_UNORM (added in
    // VK_KHR_sampler_ycbcr_conversion and promoted to Vulkan 1.1) is
    // optional.
    // Signed variant is unsupported on D3D12.
    {{kLoadShaderIndex32bpb, VK_FORMAT_G8B8G8R8_422_UNORM, true},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBR},
    // k_Y1_Cr_Y0_Cb_REP
    // VK_FORMAT_B8G8R8G8_422_UNORM (added in
    // VK_KHR_sampler_ycbcr_conversion and promoted to Vulkan 1.1) is
    // optional.
    // Signed variant is unsupported on D3D12.
    {{kLoadShaderIndex32bpb, VK_FORMAT_B8G8R8G8_422_UNORM, true},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBR},
    // k_16_16_EDRAM
    // Not usable as a texture, also has -32...32 range.
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RGGG},
    // k_8_8_8_8_A
    {{kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_UNORM},
     {kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA,
     true},
    // k_4_4_4_4
    // Components swapped in the load shader for simplicity.
    {{kLoadShaderIndexRGBA4ToARGB4, VK_FORMAT_B4G4R4A4_UNORM_PACK16},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_10_11_11
    // Runtime fallback to float16 may be enabled if normalized RGBA16 host
    // formats are not linearly filterable.
    {{kLoadShaderIndexR11G11B10ToRGBA16, VK_FORMAT_R16G16B16A16_UNORM},
     {kLoadShaderIndexR11G11B10ToRGBA16SNorm, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBR},
    // k_11_11_10
    // Runtime fallback to float16 may be enabled if normalized RGBA16 host
    // formats are not linearly filterable.
    {{kLoadShaderIndexR10G11B11ToRGBA16, VK_FORMAT_R16G16B16A16_UNORM},
     {kLoadShaderIndexR10G11B11ToRGBA16SNorm, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBR},
    // k_DXT1
    // VK_FORMAT_BC1_RGBA_UNORM_BLOCK is optional.
    {{kLoadShaderIndex64bpb, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_DXT2_3
    // VK_FORMAT_BC2_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC2_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_DXT4_5
    // VK_FORMAT_BC3_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC3_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_16_16_16_16_EDRAM
    // Not usable as a texture, also has -32...32 range.
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_24_8
    // Keep signed and unsigned sampling on the same R32 float descriptor path
    // for parity with D3D12.
    {{kLoadShaderIndexDepthUnorm, VK_FORMAT_R32_SFLOAT},
     {kLoadShaderIndexDepthUnorm, VK_FORMAT_R32_SFLOAT},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR,
     true},
    // k_24_8_FLOAT
    // Keep signed and unsigned sampling on the same R32 float descriptor path
    // for parity with D3D12.
    {{kLoadShaderIndexDepthFloat, VK_FORMAT_R32_SFLOAT},
     {kLoadShaderIndexDepthFloat, VK_FORMAT_R32_SFLOAT},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR,
     true},
    // k_16
    // VK_FORMAT_R16_UNORM and VK_FORMAT_R16_SNORM are optional.
    {{kLoadShaderIndex16bpb, VK_FORMAT_R16_UNORM},
     {kLoadShaderIndex16bpb, VK_FORMAT_R16_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR,
     true},
    // k_16_16
    // VK_FORMAT_R16G16_UNORM and VK_FORMAT_R16G16_SNORM are optional.
    {{kLoadShaderIndex32bpb, VK_FORMAT_R16G16_UNORM},
     {kLoadShaderIndex32bpb, VK_FORMAT_R16G16_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGRG,
     true},
    // k_16_16_16_16
    // VK_FORMAT_R16G16B16A16_UNORM and VK_FORMAT_R16G16B16A16_SNORM are
    // optional.
    {{kLoadShaderIndex64bpb, VK_FORMAT_R16G16B16A16_UNORM},
     {kLoadShaderIndex64bpb, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA,
     true},
    // k_16_EXPAND
    {{kLoadShaderIndex16bpb, VK_FORMAT_R16_SFLOAT},
     {kLoadShaderIndex16bpb, VK_FORMAT_R16_SFLOAT},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR,
     true},
    // k_16_16_EXPAND
    {{kLoadShaderIndex32bpb, VK_FORMAT_R16G16_SFLOAT},
     {kLoadShaderIndex32bpb, VK_FORMAT_R16G16_SFLOAT},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGRG,
     true},
    // k_16_16_16_16_EXPAND
    {{kLoadShaderIndex64bpb, VK_FORMAT_R16G16B16A16_SFLOAT},
     {kLoadShaderIndex64bpb, VK_FORMAT_R16G16B16A16_SFLOAT},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA,
     true},
    // k_16_FLOAT
    {{kLoadShaderIndex16bpb, VK_FORMAT_R16_SFLOAT},
     {kLoadShaderIndex16bpb, VK_FORMAT_R16_SFLOAT},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR,
     true},
    // k_16_16_FLOAT
    {{kLoadShaderIndex32bpb, VK_FORMAT_R16G16_SFLOAT},
     {kLoadShaderIndex32bpb, VK_FORMAT_R16G16_SFLOAT},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGRG,
     true},
    // k_16_16_16_16_FLOAT
    {{kLoadShaderIndex64bpb, VK_FORMAT_R16G16B16A16_SFLOAT},
     {kLoadShaderIndex64bpb, VK_FORMAT_R16G16B16A16_SFLOAT},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA,
     true},
    // k_32
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR},
    // k_32_32
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RGRG},
    // k_32_32_32_32
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_32_FLOAT
    {{kLoadShaderIndex32bpb, VK_FORMAT_R32_SFLOAT},
     {kLoadShaderIndex32bpb, VK_FORMAT_R32_SFLOAT},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR,
     true},
    // k_32_32_FLOAT
    {{kLoadShaderIndex64bpb, VK_FORMAT_R32G32_SFLOAT},
     {kLoadShaderIndex64bpb, VK_FORMAT_R32G32_SFLOAT},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGRG,
     true},
    // k_32_32_32_32_FLOAT
    {{kLoadShaderIndex128bpb, VK_FORMAT_R32G32B32A32_SFLOAT},
     {kLoadShaderIndex128bpb, VK_FORMAT_R32G32B32A32_SFLOAT},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA,
     true},
    // k_32_AS_8
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR},
    // k_32_AS_8_8
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RGRG},
    // k_16_MPEG
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR},
    // k_16_16_MPEG
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RGRG},
    // k_8_INTERLACED
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR},
    // k_32_AS_8_INTERLACED
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR},
    // k_32_AS_8_8_INTERLACED
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RGRG},
    // k_16_INTERLACED
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR},
    // k_16_MPEG_INTERLACED
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR},
    // k_16_16_MPEG_INTERLACED
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RGRG},
    // k_DXN
    // VK_FORMAT_BC5_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC5_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGRG},
    // k_8_8_8_8_AS_16_16_16_16
    {{kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_UNORM},
     {kLoadShaderIndex32bpb, VK_FORMAT_R8G8B8A8_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA,
     true},
    // k_DXT1_AS_16_16_16_16
    // VK_FORMAT_BC1_RGBA_UNORM_BLOCK is optional.
    {{kLoadShaderIndex64bpb, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_DXT2_3_AS_16_16_16_16
    // VK_FORMAT_BC2_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC2_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_DXT4_5_AS_16_16_16_16
    // VK_FORMAT_BC3_UNORM_BLOCK is optional.
    {{kLoadShaderIndex128bpb, VK_FORMAT_BC3_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_2_10_10_10_AS_16_16_16_16
    // Signed 2_10_10_10 is unsupported on D3D12, keep Vulkan behavior aligned.
    {{kLoadShaderIndex32bpb, VK_FORMAT_A2B10G10R10_UNORM_PACK32},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_10_11_11_AS_16_16_16_16
    // Runtime fallback to float16 may be enabled if normalized RGBA16 host
    // formats are not linearly filterable.
    {{kLoadShaderIndexR11G11B10ToRGBA16, VK_FORMAT_R16G16B16A16_UNORM},
     {kLoadShaderIndexR11G11B10ToRGBA16SNorm, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBR},
    // k_11_11_10_AS_16_16_16_16
    // Runtime fallback to float16 may be enabled if normalized RGBA16 host
    // formats are not linearly filterable.
    {{kLoadShaderIndexR10G11B11ToRGBA16, VK_FORMAT_R16G16B16A16_UNORM},
     {kLoadShaderIndexR10G11B11ToRGBA16SNorm, VK_FORMAT_R16G16B16A16_SNORM},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBR},
    // k_32_32_32_FLOAT
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RGBB},
    // k_DXT3A
    {{kLoadShaderIndexDXT3A, VK_FORMAT_R8_UNORM},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR},
    // k_DXT5A
    // VK_FORMAT_BC4_UNORM_BLOCK is optional.
    {{kLoadShaderIndex64bpb, VK_FORMAT_BC4_UNORM_BLOCK, true},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR},
    // k_CTX1
    {{kLoadShaderIndexCTX1, VK_FORMAT_R8G8_UNORM},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGRG},
    // k_DXT3A_AS_1_1_1_1
    {{kLoadShaderIndexDXT3AAs1111ToARGB4, VK_FORMAT_B4G4R4A4_UNORM_PACK16},
     {kLoadShaderIndexUnknown},
     xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_8_8_8_8_GAMMA_EDRAM
    // Not usable as a texture.
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
    // k_2_10_10_10_FLOAT_EDRAM
    // Not usable as a texture.
    {{kLoadShaderIndexUnknown}, {kLoadShaderIndexUnknown}, xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA},
};

// Vulkan requires 2x1 (4:2:2) subsampled images to have an even width.
// Always decompressing them to RGBA8 UNORM for D3D12 parity.

const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatGBGRUnaligned = {
    {kLoadShaderIndexGBGR8ToRGB8, VK_FORMAT_R8G8B8A8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::XE_GPU_TEXTURE_SWIZZLE_RGBR,
    false};

const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatBGRGUnaligned = {
    {kLoadShaderIndexBGRG8ToRGB8, VK_FORMAT_R8G8B8A8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::XE_GPU_TEXTURE_SWIZZLE_RGBR,
    false};

// Keep BC unaligned fallback mapping compatible with the D3D12 texture cache
// decompression mapping.
const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatDXT1Unaligned = {
    {kLoadShaderIndexDXT1ToRGBA8, VK_FORMAT_R8G8B8A8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA,
    false};

const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatDXT2_3Unaligned = {
    {kLoadShaderIndexDXT3ToRGBA8, VK_FORMAT_R8G8B8A8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA,
    false};

const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatDXT4_5Unaligned = {
    {kLoadShaderIndexDXT5ToRGBA8, VK_FORMAT_R8G8B8A8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA,
    false};

const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatDXNUnaligned = {
    {kLoadShaderIndexDXNToRG8, VK_FORMAT_R8G8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::XE_GPU_TEXTURE_SWIZZLE_RGRG,
    false};

const VulkanTextureCache::HostFormatPair VulkanTextureCache::kHostFormatDXT5AUnaligned = {
    {kLoadShaderIndexDXT5AToR8, VK_FORMAT_R8_UNORM, false, true},
    {kLoadShaderIndexUnknown},
    xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR,
    false};

VulkanTextureCache::~VulkanTextureCache() {
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  for (const std::pair<const SamplerParameters, Sampler>& sampler_pair : samplers_) {
    dfn.vkDestroySampler(device, sampler_pair.second.sampler, nullptr);
  }
  samplers_.clear();
  custom_border_color_sampler_count_ = 0;
  COUNT_profile_set("gpu/texture_cache/vulkan/samplers", 0);
  sampler_used_last_ = nullptr;
  sampler_used_first_ = nullptr;

  if (null_image_view_3d_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, null_image_view_3d_, nullptr);
  }
  if (null_image_view_cube_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, null_image_view_cube_, nullptr);
  }
  if (null_image_view_2d_array_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, null_image_view_2d_array_, nullptr);
  }
  if (null_image_3d_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImage(device, null_image_3d_, nullptr);
  }
  if (null_image_2d_array_cube_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImage(device, null_image_2d_array_cube_, nullptr);
  }
  for (VkDeviceMemory null_images_memory : null_images_memory_) {
    if (null_images_memory != VK_NULL_HANDLE) {
      dfn.vkFreeMemory(device, null_images_memory, nullptr);
    }
  }
  for (VkPipeline load_pipeline : load_pipelines_scaled_) {
    if (load_pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, load_pipeline, nullptr);
    }
  }
  for (VkPipeline load_pipeline : load_pipelines_) {
    if (load_pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, load_pipeline, nullptr);
    }
  }
  if (load_pipeline_layout_ != VK_NULL_HANDLE) {
    dfn.vkDestroyPipelineLayout(device, load_pipeline_layout_, nullptr);
  }
  for (VkPipeline direct_load_pipeline : direct_load_pipelines_) {
    if (direct_load_pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, direct_load_pipeline, nullptr);
    }
  }
  if (direct_load_pipeline_layout_ != VK_NULL_HANDLE) {
    dfn.vkDestroyPipelineLayout(device, direct_load_pipeline_layout_, nullptr);
  }
  if (shared_memory_persistent_descriptor_pool_ != VK_NULL_HANDLE) {
    dfn.vkDestroyDescriptorPool(device, shared_memory_persistent_descriptor_pool_, nullptr);
  }

  // Textures memory is allocated using the Vulkan Memory Allocator, destroy all
  // textures before destroying VMA.
  DestroyAllTextures(true);

  // After the textures, which free their direct load descriptors into them.
  for (VkDescriptorPool direct_load_descriptor_pool : direct_load_descriptor_pools_) {
    dfn.vkDestroyDescriptorPool(device, direct_load_descriptor_pool, nullptr);
  }
  if (direct_load_descriptor_set_layout_ != VK_NULL_HANDLE) {
    dfn.vkDestroyDescriptorSetLayout(device, direct_load_descriptor_set_layout_, nullptr);
  }
  direct_load_verifications_.push_back(direct_load_verification_pending_);
  for (const DirectLoadVerification& verification : direct_load_verifications_) {
    for (size_t i = 0; i < verification.buffers.size(); ++i) {
      if (verification.buffers[i] != VK_NULL_HANDLE) {
        vmaDestroyBuffer(vma_allocator_, verification.buffers[i], verification.allocations[i]);
      }
    }
  }
  direct_load_verifications_.clear();
  for (const ReplacementStagingBuffer& staging : replacement_staging_buffers_) {
    vmaDestroyBuffer(vma_allocator_, staging.buffer, staging.allocation);
  }
  replacement_staging_buffers_.clear();

  // Clean up sparse scaled resolve resources (heaps and sparse buffers)
  ShutdownSparseScaledResolve();

  // Clean up simple scaled resolve buffers before destroying VMA
  // The command processor should ensure all GPU operations are complete
  // before the texture cache is destroyed
  for (ScaledResolveBuffer& buffer : scaled_resolve_buffers_) {
    if (buffer.buffer != VK_NULL_HANDLE) {
      vmaDestroyBuffer(vma_allocator_, buffer.buffer, buffer.allocation);
    }
  }
  scaled_resolve_buffers_.clear();

  if (vma_allocator_ != VK_NULL_HANDLE) {
    vmaDestroyAllocator(vma_allocator_);
  }
}

void VulkanTextureCache::CompletedSubmissionUpdated(uint64_t completed_submission_index) {
  TextureCache::CompletedSubmissionUpdated(completed_submission_index);

  // Staging buffers of replacement textures whose copies are done.
  auto staging_it = replacement_staging_buffers_.begin();
  while (staging_it != replacement_staging_buffers_.end()) {
    if (staging_it->submission_index > completed_submission_index) {
      ++staging_it;
      continue;
    }
    vmaDestroyBuffer(vma_allocator_, staging_it->buffer, staging_it->allocation);
    staging_it = replacement_staging_buffers_.erase(staging_it);
  }

  if (!direct_load_verifications_.empty()) {
    CompareDirectLoadVerification(completed_submission_index);
  }
}

void VulkanTextureCache::BeginSubmission(uint64_t new_submission_index) {
  TextureCache::BeginSubmission(new_submission_index);

  if (!null_images_cleared_ && null_image_2d_array_cube_ != VK_NULL_HANDLE &&
      null_image_3d_ != VK_NULL_HANDLE) {
    VkImage null_images[] = {null_image_2d_array_cube_, null_image_3d_};
    VkImageSubresourceRange null_image_subresource_range(
        ui::vulkan::util::InitializeSubresourceRange());
    for (size_t i = 0; i < rex::countof(null_images); ++i) {
      command_processor_.PushImageMemoryBarrier(
          null_images[i], null_image_subresource_range, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
          VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
          false);
    }
    command_processor_.SubmitBarriers(true);
    DeferredCommandBuffer& command_buffer = command_processor_.deferred_command_buffer();
    VkClearColorValue null_image_clear_color = kInvalidTextureFetchFallbackColor;
    for (size_t i = 0; i < rex::countof(null_images); ++i) {
      command_buffer.CmdVkClearColorImage(null_images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                          &null_image_clear_color, 1,
                                          &null_image_subresource_range);
    }
    for (size_t i = 0; i < rex::countof(null_images); ++i) {
      command_processor_.PushImageMemoryBarrier(
          null_images[i], null_image_subresource_range, VK_PIPELINE_STAGE_TRANSFER_BIT,
          guest_shader_pipeline_stages_, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, false);
    }
    null_images_cleared_ = true;
  }
}

void VulkanTextureCache::BeginFrame() {
  TextureCache::BeginFrame();

  std::memset(unsupported_format_features_used_, 0, sizeof(unsupported_format_features_used_));
  direct_load_verifications_in_frame_ = 0;
}

void VulkanTextureCache::EndFrame() {
  bool unsupported_header_written = false;
  for (uint32_t i = 0; i < 64; ++i) {
    uint32_t unsupported_features = unsupported_format_features_used_[i];
    if (!unsupported_features) {
      continue;
    }
    if (!unsupported_header_written) {
      REXGPU_ERROR("Unsupported texture formats used in the frame:");
      unsupported_header_written = true;
    }
    REXGPU_ERROR("* {}{}{}{}", FormatInfo::Get(xenos::TextureFormat(i))->name,
                 unsupported_features & kUnsupportedResourceBit ? " resource" : "",
                 unsupported_features & kUnsupportedUnormBit ? " unsigned" : "",
                 unsupported_features & kUnsupportedSnormBit ? " signed" : "");
    unsupported_format_features_used_[i] = 0;
  }
}

void VulkanTextureCache::RequestTextures(uint32_t used_texture_mask) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  TextureCache::RequestTextures(used_texture_mask);

  // Pre-create 3D-as-2D wrappers while still in texture request phase.
  if (REXCVAR_GET(gpu_3d_to_2d_texture)) {
    uint32_t textures_3d = used_texture_mask;
    uint32_t index_3d;
    while (rex::bit_scan_forward(textures_3d, &index_3d)) {
      textures_3d &= ~(uint32_t(1) << index_3d);
      const TextureBinding* binding = GetValidTextureBinding(index_3d);
      if (!binding || binding->key.dimension != xenos::DataDimension::k3D) {
        continue;
      }
      VulkanTexture* texture = static_cast<VulkanTexture*>(binding->texture);
      if (texture) {
        texture->GetOrCreate3DAs2DImageView(false, binding->host_swizzle);
      }
      VulkanTexture* texture_signed = static_cast<VulkanTexture*>(binding->texture_signed);
      if (texture_signed) {
        texture_signed->GetOrCreate3DAs2DImageView(true, binding->host_swizzle);
      }
    }
  }

  // Transition the textures into the needed usage.
  VkPipelineStageFlags dst_stage_mask;
  VkAccessFlags dst_access_mask;
  VkImageLayout new_layout;
  GetTextureUsageMasks(VulkanTexture::Usage::kGuestShaderSampled, dst_stage_mask, dst_access_mask,
                       new_layout);
  uint32_t textures_remaining = used_texture_mask;
  uint32_t index;
  while (rex::bit_scan_forward(textures_remaining, &index)) {
    textures_remaining &= ~(uint32_t(1) << index);
    const TextureBinding* binding = GetValidTextureBinding(index);
    if (!binding) {
      continue;
    }
    VulkanTexture* binding_texture = static_cast<VulkanTexture*>(binding->texture);
    if (binding_texture != nullptr) {
      // Will be referenced by the command buffer, so mark as used.
      binding_texture->MarkAsUsed();
      VulkanTexture::Usage old_usage =
          binding_texture->SetUsage(VulkanTexture::Usage::kGuestShaderSampled);
      if (old_usage != VulkanTexture::Usage::kGuestShaderSampled) {
        VkPipelineStageFlags src_stage_mask;
        VkAccessFlags src_access_mask;
        VkImageLayout old_layout;
        GetTextureUsageMasks(old_usage, src_stage_mask, src_access_mask, old_layout);
        command_processor_.PushImageMemoryBarrier(binding_texture->image(),
                                                  ui::vulkan::util::InitializeSubresourceRange(),
                                                  src_stage_mask, dst_stage_mask, src_access_mask,
                                                  dst_access_mask, old_layout, new_layout);
      }
    }
    VulkanTexture* binding_texture_signed = static_cast<VulkanTexture*>(binding->texture_signed);
    if (binding_texture_signed != nullptr) {
      binding_texture_signed->MarkAsUsed();
      VulkanTexture::Usage old_usage =
          binding_texture_signed->SetUsage(VulkanTexture::Usage::kGuestShaderSampled);
      if (old_usage != VulkanTexture::Usage::kGuestShaderSampled) {
        VkPipelineStageFlags src_stage_mask;
        VkAccessFlags src_access_mask;
        VkImageLayout old_layout;
        GetTextureUsageMasks(old_usage, src_stage_mask, src_access_mask, old_layout);
        command_processor_.PushImageMemoryBarrier(binding_texture_signed->image(),
                                                  ui::vulkan::util::InitializeSubresourceRange(),
                                                  src_stage_mask, dst_stage_mask, src_access_mask,
                                                  dst_access_mask, old_layout, new_layout);
      }
    }
  }
}

VkImageView VulkanTextureCache::GetActiveBindingOrNullImageView(uint32_t fetch_constant_index,
                                                                xenos::FetchOpDimension dimension,
                                                                bool is_signed) {
  VkImageView image_view = VK_NULL_HANDLE;
  const TextureBinding* binding = GetValidTextureBinding(fetch_constant_index);
  if (binding && AreDimensionsCompatible(dimension, binding->key.dimension)) {
    bool force_special_view =
        binding->key.dimension == xenos::DataDimension::k3D &&
        (dimension == xenos::FetchOpDimension::k1D || dimension == xenos::FetchOpDimension::k2D);
    if (force_special_view) {
      Texture* texture = nullptr;
      bool use_signed = texture_util::IsSignedViewBound(binding->swizzled_signs, is_signed) &&
                        texture_util::IsAnySignSigned(binding->swizzled_signs);
      if (use_signed && IsSignedVersionSeparateForFormat(binding->key)) {
        texture = binding->texture_signed;
      } else {
        texture = binding->texture;
      }
      if (texture) {
        image_view = static_cast<VulkanTexture*>(texture)->GetOrCreate3DAs2DImageView(
            use_signed, binding->host_swizzle);
      }
    } else {
      const VulkanTextureBinding& vulkan_binding = vulkan_texture_bindings_[fetch_constant_index];
      image_view =
          texture_util::IsSignedViewBound(binding->swizzled_signs, is_signed)
              ? vulkan_binding.image_view_signed
              : vulkan_binding.image_view_unsigned;
    }
  }
  if (image_view != VK_NULL_HANDLE) {
    return image_view;
  }
  if (command_processor_.GetVulkanDevice()->properties().nullDescriptor) {
    return VK_NULL_HANDLE;
  }
  switch (dimension) {
    case xenos::FetchOpDimension::k3DOrStacked:
      return null_image_view_3d_;
    case xenos::FetchOpDimension::kCube:
      return null_image_view_cube_;
    default:
      return null_image_view_2d_array_;
  }
}

VulkanTextureCache::SamplerParameters VulkanTextureCache::GetSamplerParameters(
    const VulkanShader::SamplerBinding& binding) const {
  const auto& regs = register_file();
  xenos::xe_gpu_texture_fetch_t fetch = regs.GetTextureFetch(binding.fetch_constant);

  SamplerParameters parameters;

  xenos::ClampMode fetch_clamp_x, fetch_clamp_y, fetch_clamp_z;
  texture_util::GetClampModesForDimension(fetch, fetch_clamp_x, fetch_clamp_y, fetch_clamp_z);
  parameters.clamp_x = NormalizeClampMode(fetch_clamp_x);
  parameters.clamp_y = NormalizeClampMode(fetch_clamp_y);
  parameters.clamp_z = NormalizeClampMode(fetch_clamp_z);
  if (xenos::ClampModeUsesBorder(parameters.clamp_x) ||
      xenos::ClampModeUsesBorder(parameters.clamp_y) ||
      xenos::ClampModeUsesBorder(parameters.clamp_z)) {
    if (binding.border_color_forced) {
      // getBCF's black and white border samplers.
      parameters.border_color = binding.forced_border_color;
    } else {
      parameters.border_color = fetch.border_color;
      parameters.force_bc_w_to_max = fetch.force_bc_w_to_max;
    }
  } else {
    parameters.border_color = xenos::BorderColor::k_ABGR_Black;
  }

  xenos::TextureFilter mag_filter = binding.mag_filter == xenos::TextureFilter::kUseFetchConst
                                        ? fetch.mag_filter
                                        : binding.mag_filter;
  parameters.mag_linear = mag_filter == xenos::TextureFilter::kLinear;
  xenos::TextureFilter min_filter = binding.min_filter == xenos::TextureFilter::kUseFetchConst
                                        ? fetch.min_filter
                                        : binding.min_filter;
  parameters.min_linear = min_filter == xenos::TextureFilter::kLinear;
  xenos::TextureFilter mip_filter = binding.mip_filter == xenos::TextureFilter::kUseFetchConst
                                        ? fetch.mip_filter
                                        : binding.mip_filter;
  parameters.mip_linear = mip_filter == xenos::TextureFilter::kLinear;
  xenos::AnisoFilter aniso_filter = binding.aniso_filter == xenos::AnisoFilter::kUseFetchConst
                                        ? fetch.aniso_filter
                                        : binding.aniso_filter;
  parameters.mip_base_map = mip_filter == xenos::TextureFilter::kBaseMap;

  uint32_t base_page, mip_min_level, mip_max_level;
  texture_util::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, &base_page,
                                                 nullptr, &mip_min_level, &mip_max_level);
  if (parameters.mip_base_map && base_page != 0) {
    mip_min_level = 0;
  }
  parameters.mip_min_level = mip_min_level;
  bool has_mips = mip_max_level > mip_min_level;
  // Apply anisotropic override, but only for mipmapped textures
  // that are already using bilinear/trilinear filtering.
  int32_t anisotropic_override = REXCVAR_GET(anisotropic_override);
  if (anisotropic_override > -1 && anisotropic_override < 6 && has_mips &&
      !parameters.mip_base_map && parameters.mag_linear && parameters.min_linear &&
      (mip_filter == xenos::TextureFilter::kPoint || mip_filter == xenos::TextureFilter::kLinear)) {
    aniso_filter = xenos::AnisoFilter(anisotropic_override);
  }
  parameters.aniso_filter = std::min(aniso_filter, max_anisotropy_);

  // Fall back to point sampling if the host can't linearly filter the formats
  // the texture will be sampled through. Anisotropic filtering implies linear
  // filtering too.
  if (parameters.mag_linear || parameters.min_linear || parameters.mip_linear ||
      parameters.aniso_filter != xenos::AnisoFilter::kDisabled) {
    bool linear_filterable = false;
    TextureKey texture_key;
    uint8_t texture_swizzled_signs;
    BindingInfoFromFetchConstant(fetch, texture_key, &texture_swizzled_signs);
    if (texture_key.is_valid) {
      const HostFormatPair& host_format_pair = GetHostFormatPair(texture_key);
      linear_filterable = (!texture_util::IsAnySignNotSigned(texture_swizzled_signs) ||
                           host_format_pair.format_unsigned.linear_filterable) &&
                          (!texture_util::IsAnySignSigned(texture_swizzled_signs) ||
                           host_format_pair.format_signed.linear_filterable);
    }
    if (!linear_filterable) {
      parameters.mag_linear = 0;
      parameters.min_linear = 0;
      parameters.mip_linear = 0;
      parameters.aniso_filter = xenos::AnisoFilter::kDisabled;
    }
  }

  return parameters;
}

VkSampler VulkanTextureCache::UseSampler(SamplerParameters parameters, bool& has_overflown_out) {
  assert_true(command_processor_.submission_open());
  uint64_t submission_current = command_processor_.GetCurrentSubmission();

  // Try to find an existing sampler.
  auto it_existing = samplers_.find(parameters);
  if (it_existing != samplers_.end()) {
    std::pair<const SamplerParameters, Sampler>& sampler = *it_existing;
    assert_true(sampler.second.last_usage_submission <= submission_current);
    // This is called very frequently, don't relink unless needed for caching.
    if (sampler.second.last_usage_submission < submission_current) {
      // Move to the front of the LRU queue.
      sampler.second.last_usage_submission = submission_current;
      if (sampler.second.used_next) {
        if (sampler.second.used_previous) {
          sampler.second.used_previous->second.used_next = sampler.second.used_next;
        } else {
          sampler_used_first_ = sampler.second.used_next;
        }
        sampler.second.used_next->second.used_previous = sampler.second.used_previous;
        sampler.second.used_previous = sampler_used_last_;
        sampler.second.used_next = nullptr;
        sampler_used_last_->second.used_next = &sampler;
        sampler_used_last_ = &sampler;
      }
    }
    has_overflown_out = false;
    return sampler.second.sampler;
  }

  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // See if an existing sampler can be destroyed to create space for the new
  // one.
  if (samplers_.size() >= sampler_max_count_) {
    assert_not_null(sampler_used_first_);
    if (!sampler_used_first_) {
      has_overflown_out = false;
      return VK_NULL_HANDLE;
    }
    if (sampler_used_first_->second.last_usage_submission >
        command_processor_.GetCompletedSubmission()) {
      has_overflown_out = true;
      return VK_NULL_HANDLE;
    }
    auto it_reuse = samplers_.find(sampler_used_first_->first);
    if (sampler_used_first_->second.uses_custom_border_color) {
      assert_true(custom_border_color_sampler_count_ > 0);
      if (custom_border_color_sampler_count_) {
        --custom_border_color_sampler_count_;
      }
    }
    dfn.vkDestroySampler(device, sampler_used_first_->second.sampler, nullptr);
    if (sampler_used_first_->second.used_next) {
      sampler_used_first_->second.used_next->second.used_previous =
          sampler_used_first_->second.used_previous;
    } else {
      sampler_used_last_ = sampler_used_first_->second.used_previous;
    }
    sampler_used_first_ = sampler_used_first_->second.used_next;
    assert_true(it_reuse != samplers_.end());
    if (it_reuse != samplers_.end()) {
      // This destroys the Sampler object.
      samplers_.erase(it_reuse);
      COUNT_profile_set("gpu/texture_cache/vulkan/samplers", samplers_.size());
    } else {
      has_overflown_out = false;
      return VK_NULL_HANDLE;
    }
  }

  // Create a new sampler and make it the least recently used.
  // The values are normalized, and unsupported ones are excluded, in
  // GetSamplerParameters.
  VkSamplerCreateInfo sampler_create_info = {};
  sampler_create_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  if (vulkan_device->properties().nonSeamlessCubeMap && REXCVAR_GET(non_seamless_cube_map)) {
    sampler_create_info.flags |= VK_SAMPLER_CREATE_NON_SEAMLESS_CUBE_MAP_BIT_EXT;
  }
  sampler_create_info.magFilter = parameters.mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  sampler_create_info.minFilter = parameters.min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  sampler_create_info.mipmapMode =
      parameters.mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
  static const VkSamplerAddressMode kAddressModeMap[] = {
      // kRepeat
      VK_SAMPLER_ADDRESS_MODE_REPEAT,
      // kMirroredRepeat
      VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
      // kClampToEdge
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      // kMirrorClampToEdge
      VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
      // kClampToHalfway
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      // kMirrorClampToHalfway
      VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
      // kClampToBorder
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
      // kMirrorClampToBorder
      VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
  };
  sampler_create_info.addressModeU = kAddressModeMap[uint32_t(parameters.clamp_x)];
  sampler_create_info.addressModeV = kAddressModeMap[uint32_t(parameters.clamp_y)];
  sampler_create_info.addressModeW = kAddressModeMap[uint32_t(parameters.clamp_z)];
  // LOD biasing is performed in shaders.
  if (parameters.aniso_filter != xenos::AnisoFilter::kDisabled) {
    sampler_create_info.anisotropyEnable = VK_TRUE;
    sampler_create_info.maxAnisotropy =
        float(UINT32_C(1) << (uint32_t(parameters.aniso_filter) -
                              uint32_t(xenos::AnisoFilter::kMax_1_1)));
  }
  sampler_create_info.minLod = float(parameters.mip_min_level);
  if (parameters.mip_base_map) {
    assert_false(parameters.mip_linear);
    sampler_create_info.maxLod = sampler_create_info.minLod + 0.25f;
  } else {
    sampler_create_info.maxLod = VK_LOD_CLAMP_NONE;
  }
  bool uses_custom_border_color = false;
  VkSamplerCustomBorderColorCreateInfoEXT sampler_custom_border_color_create_info = {};
  const bool custom_border_colors_supported = vulkan_device->properties().customBorderColors;
  const bool custom_border_color_slots_available =
      custom_border_color_sampler_count_ < vulkan_device->properties().maxCustomBorderColorSamplers;
  switch (parameters.border_color) {
    case xenos::BorderColor::k_ABGR_White:
      sampler_create_info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
      break;
    case xenos::BorderColor::k_ACBYCR_Black:
    case xenos::BorderColor::k_ACBCRY_Black:
      if (custom_border_colors_supported && custom_border_color_slots_available) {
        sampler_create_info.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
        sampler_custom_border_color_create_info.sType =
            VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT;
        sampler_custom_border_color_create_info.pNext = sampler_create_info.pNext;
        sampler_custom_border_color_create_info.customBorderColor.float32[0] =
            parameters.border_color == xenos::BorderColor::k_ACBYCR_Black ? 0.5f : 0.0f;
        sampler_custom_border_color_create_info.customBorderColor.float32[1] =
            parameters.border_color == xenos::BorderColor::k_ACBYCR_Black ? 0.0f : 0.5f;
        sampler_custom_border_color_create_info.customBorderColor.float32[2] = 0.5f;
        sampler_custom_border_color_create_info.customBorderColor.float32[3] =
            parameters.force_bc_w_to_max ? 1.0f : 0.0f;
        sampler_custom_border_color_create_info.format =
            vulkan_device->properties().customBorderColorWithoutFormat
                ? VK_FORMAT_UNDEFINED
                : VK_FORMAT_R32G32B32A32_SFLOAT;
        sampler_create_info.pNext = &sampler_custom_border_color_create_info;
        uses_custom_border_color = true;
      } else {
        static bool custom_border_color_fallback_logged = false;
        if (!custom_border_color_fallback_logged) {
          custom_border_color_fallback_logged = true;
          if (!custom_border_colors_supported) {
            REXGPU_WARN(
                "VulkanTextureCache: VK_EXT_custom_border_color support is unavailable; "
                "falling back to transparent black for YCbCr border color sampling");
          } else {
            REXGPU_WARN(
                "VulkanTextureCache: maxCustomBorderColorSamplers limit ({}) reached; "
                "falling back to transparent black for additional YCbCr border samplers",
                vulkan_device->properties().maxCustomBorderColorSamplers);
          }
        }
        sampler_create_info.borderColor = parameters.force_bc_w_to_max
                                              ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                                              : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
      }
      break;
    default:
      sampler_create_info.borderColor = parameters.force_bc_w_to_max
                                            ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                                            : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
      break;
  }
  VkSampler vulkan_sampler;
  if (dfn.vkCreateSampler(device, &sampler_create_info, nullptr, &vulkan_sampler) != VK_SUCCESS) {
    REXGPU_ERROR(
        "VulkanTextureCache: Failed to create the sampler for parameters "
        "0x{:08X}",
        parameters.value);
    has_overflown_out = false;
    return VK_NULL_HANDLE;
  }
  std::pair<const SamplerParameters, Sampler>& new_sampler =
      *(samplers_
            .emplace(std::piecewise_construct, std::forward_as_tuple(parameters),
                     std::forward_as_tuple())
            .first);
  COUNT_profile_set("gpu/texture_cache/vulkan/samplers", samplers_.size());
  new_sampler.second.sampler = vulkan_sampler;
  new_sampler.second.uses_custom_border_color = uses_custom_border_color;
  new_sampler.second.last_usage_submission = submission_current;
  new_sampler.second.used_previous = sampler_used_last_;
  new_sampler.second.used_next = nullptr;
  if (uses_custom_border_color) {
    ++custom_border_color_sampler_count_;
  }
  if (sampler_used_last_) {
    sampler_used_last_->second.used_next = &new_sampler;
  } else {
    sampler_used_first_ = &new_sampler;
  }
  sampler_used_last_ = &new_sampler;
  return vulkan_sampler;
}

uint64_t VulkanTextureCache::GetSubmissionToAwaitOnSamplerOverflow(
    uint32_t overflowed_sampler_count) const {
  if (!overflowed_sampler_count) {
    return 0;
  }
  std::pair<const SamplerParameters, Sampler>* sampler_used = sampler_used_first_;
  if (!sampler_used_first_) {
    return 0;
  }
  for (uint32_t samplers_remaining = overflowed_sampler_count - 1; samplers_remaining;
       --samplers_remaining) {
    std::pair<const SamplerParameters, Sampler>* sampler_used_next = sampler_used->second.used_next;
    if (!sampler_used_next) {
      break;
    }
    sampler_used = sampler_used_next;
  }
  return sampler_used->second.last_usage_submission;
}

VkImageView VulkanTextureCache::RequestSwapTexture(uint32_t& width_scaled_out,
                                                   uint32_t& height_scaled_out,
                                                   xenos::TextureFormat& format_out,
                                                   uint32_t* width_unscaled_out,
                                                   uint32_t* height_unscaled_out,
                                                   bool* swap_source_needs_rb_swap_out) {
  const auto& regs = register_file();
  xenos::xe_gpu_texture_fetch_t fetch = regs.GetTextureFetch(0);
  TextureKey key;
  BindingInfoFromFetchConstant(fetch, key, nullptr);
  if (!key.is_valid || key.base_page == 0 || key.dimension != xenos::DataDimension::k2DOrStacked) {
    return nullptr;
  }
  VulkanTexture* texture = static_cast<VulkanTexture*>(FindOrCreateTexture(key));
  if (!texture) {
    return VK_NULL_HANDLE;
  }
  // Loaded (if outdated) before the view is chosen: a texture copied from a
  // render target may store red and blue the other way around.
  if (!LoadTextureData(*texture)) {
    return VK_NULL_HANDLE;
  }
  uint32_t host_swizzle =
      texture->ViewSwizzle(GuestToHostSwizzle(fetch.swizzle, GetHostFormatSwizzle(key)));
  if (swap_source_needs_rb_swap_out) {
    auto swizzle_component = [](uint32_t swizzle,
                                uint32_t component_index) -> xenos::XE_GPU_TEXTURE_SWIZZLE {
      return xenos::XE_GPU_TEXTURE_SWIZZLE((swizzle >> (3 * component_index)) & 0b111);
    };
    *swap_source_needs_rb_swap_out =
        swizzle_component(host_swizzle, 0) == xenos::XE_GPU_TEXTURE_SWIZZLE_B &&
        swizzle_component(host_swizzle, 1) == xenos::XE_GPU_TEXTURE_SWIZZLE_G &&
        swizzle_component(host_swizzle, 2) == xenos::XE_GPU_TEXTURE_SWIZZLE_R;
  }
  VkImageView texture_view = texture->GetView(false, host_swizzle, false);
  if (texture_view == VK_NULL_HANDLE) {
    return VK_NULL_HANDLE;
  }
  texture->MarkAsUsed();
  VulkanTexture::Usage old_usage = texture->SetUsage(VulkanTexture::Usage::kSwapSampled);
  if (old_usage != VulkanTexture::Usage::kSwapSampled) {
    VkPipelineStageFlags src_stage_mask, dst_stage_mask;
    VkAccessFlags src_access_mask, dst_access_mask;
    VkImageLayout old_layout, new_layout;
    GetTextureUsageMasks(old_usage, src_stage_mask, src_access_mask, old_layout);
    GetTextureUsageMasks(VulkanTexture::Usage::kSwapSampled, dst_stage_mask, dst_access_mask,
                         new_layout);
    command_processor_.PushImageMemoryBarrier(
        texture->image(), ui::vulkan::util::InitializeSubresourceRange(), src_stage_mask,
        dst_stage_mask, src_access_mask, dst_access_mask, old_layout, new_layout);
  }
  // Only texture->key, not the result of BindingInfoFromFetchConstant, contains
  // whether the texture is scaled.
  key = texture->key();
  if (width_unscaled_out) {
    *width_unscaled_out = key.GetWidth();
  }
  if (height_unscaled_out) {
    *height_unscaled_out = key.GetHeight();
  }
  width_scaled_out = key.GetWidth() * (key.scaled_resolve ? draw_resolution_scale_x() : 1);
  height_scaled_out = key.GetHeight() * (key.scaled_resolve ? draw_resolution_scale_y() : 1);
  format_out = key.format;
  return texture_view;
}

bool VulkanTextureCache::IsSignedVersionSeparateForFormat(TextureKey key) const {
  const HostFormatPair& host_format_pair = GetHostFormatPair(key);
  if (host_format_pair.format_unsigned.format == VK_FORMAT_UNDEFINED ||
      host_format_pair.format_signed.format == VK_FORMAT_UNDEFINED) {
    // Just one signedness.
    return false;
  }
  return !host_format_pair.unsigned_signed_compatible;
}

bool VulkanTextureCache::IsScaledResolveSupportedForFormat(TextureKey key) const {
  if (!IsDrawResolutionScaled()) {
    return false;
  }
  const HostFormatPair& host_format_pair = GetHostFormatPair(key);
  bool host_format_is_signed;
  if (IsSignedVersionSeparateForFormat(key)) {
    host_format_is_signed = bool(key.signed_separate);
  } else {
    host_format_is_signed = host_format_pair.format_unsigned.load_shader == kLoadShaderIndexUnknown;
  }
  LoadShaderIndex load_shader =
      (host_format_is_signed ? host_format_pair.format_signed : host_format_pair.format_unsigned)
          .load_shader;
  return load_shader != kLoadShaderIndexUnknown &&
         load_pipelines_scaled_[load_shader] != VK_NULL_HANDLE;
}

uint32_t VulkanTextureCache::GetHostFormatSwizzle(TextureKey key) const {
  return GetHostFormatPair(key).swizzle;
}

uint32_t VulkanTextureCache::GetMaxHostTextureWidthHeight(xenos::DataDimension dimension) const {
  const ui::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->properties();
  switch (dimension) {
    case xenos::DataDimension::k1D:
    case xenos::DataDimension::k2DOrStacked:
      // 1D and 2D are emulated as 2D arrays.
      return device_properties.maxImageDimension2D;
    case xenos::DataDimension::k3D:
      return device_properties.maxImageDimension3D;
    case xenos::DataDimension::kCube:
      return device_properties.maxImageDimensionCube;
    default:
      assert_unhandled_case(dimension);
      return 0;
  }
}

uint32_t VulkanTextureCache::GetMaxHostTextureDepthOrArraySize(
    xenos::DataDimension dimension) const {
  const ui::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->properties();
  switch (dimension) {
    case xenos::DataDimension::k1D:
    case xenos::DataDimension::k2DOrStacked:
      // 1D and 2D are emulated as 2D arrays.
      return device_properties.maxImageArrayLayers;
    case xenos::DataDimension::k3D:
      return device_properties.maxImageDimension3D;
    case xenos::DataDimension::kCube:
      // Not requesting the imageCubeArray feature, and the Xenos doesn't
      // support cube map arrays.
      return 6;
    default:
      assert_unhandled_case(dimension);
      return 0;
  }
}

std::unique_ptr<TextureCache::Texture> VulkanTextureCache::CreateTexture(TextureKey key) {
  uint32_t width = key.GetWidth();
  uint32_t height = key.GetHeight();
  if (key.scaled_resolve) {
    width *= draw_resolution_scale_x();
    height *= draw_resolution_scale_y();
  }
  return CreateVulkanTexture(key, width, height, key.mip_max_level + 1, GetDirectLoadKind(key));
}

void VulkanTextureCache::GetTextureImageFormats(TextureKey key, VkFormat (&formats)[2]) const {
  formats[0] = VK_FORMAT_UNDEFINED;
  formats[1] = VK_FORMAT_UNDEFINED;
  const HostFormatPair& host_format = GetHostFormatPair(key);
  if (host_format.format_signed.format == VK_FORMAT_UNDEFINED) {
    // Only the unsigned format may be available, if at all.
    formats[0] = host_format.format_unsigned.format;
  } else if (host_format.format_unsigned.format == VK_FORMAT_UNDEFINED) {
    // Only the signed format may be available, if at all.
    formats[0] = host_format.format_signed.format;
  } else {
    // Both unsigned and signed formats are available.
    if (IsSignedVersionSeparateForFormat(key)) {
      formats[0] = key.signed_separate ? host_format.format_signed.format
                                       : host_format.format_unsigned.format;
    } else {
      // Same format for unsigned and signed, or compatible formats.
      formats[0] = host_format.format_unsigned.format;
      if (host_format.format_signed.format != host_format.format_unsigned.format) {
        assert_not_zero(host_format.unsigned_signed_compatible);
        formats[1] = host_format.format_signed.format;
      }
    }
  }
}

std::unique_ptr<VulkanTextureCache::VulkanTexture> VulkanTextureCache::CreateVulkanTexture(
    TextureKey key, uint32_t width, uint32_t height, uint32_t mip_levels, int direct_load_kind) {
  // The image's format, the other one of a mutable signed / unsigned pair, and
  // the direct load view's.
  VkFormat formats[3] = {VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
  {
    VkFormat image_formats[2];
    GetTextureImageFormats(key, image_formats);
    formats[0] = image_formats[0];
    formats[1] = image_formats[1];
  }
  if (formats[0] == VK_FORMAT_UNDEFINED) {
    unsupported_format_features_used_[uint32_t(key.format)] |= kUnsupportedResourceBit;
    return nullptr;
  }

  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  bool is_3d = key.dimension == xenos::DataDimension::k3D;
  uint32_t depth_or_array_size = key.GetDepthOrArraySize();

  VkImageCreateInfo image_create_info;
  VkImageCreateInfo* image_create_info_last = &image_create_info;
  image_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image_create_info.pNext = nullptr;
  image_create_info.flags = 0;
  if (formats[1] != VK_FORMAT_UNDEFINED) {
    image_create_info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
  }
  if (key.dimension == xenos::DataDimension::kCube) {
    image_create_info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
  }
  image_create_info.imageType = is_3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
  image_create_info.format = formats[0];
  image_create_info.extent.width = width;
  image_create_info.extent.height = height;
  image_create_info.extent.depth = is_3d ? depth_or_array_size : 1;
  image_create_info.mipLevels = mip_levels;
  image_create_info.arrayLayers = is_3d ? 1 : depth_or_array_size;
  image_create_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_create_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  image_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_create_info.queueFamilyIndexCount = 0;
  image_create_info.pQueueFamilyIndices = nullptr;
  image_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  uint32_t view_format_count = formats[1] != VK_FORMAT_UNDEFINED ? 2 : 1;
  if (direct_load_kind >= 0) {
    // Written through an unsigned integer view of the same size, whose
    // format supports storage where the image's may not (extended usage).
    // The transfer source is for vulkan_texture_load_direct_verify.
    image_create_info.flags |=
        VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    image_create_info.usage |= VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    formats[view_format_count++] = kDirectLoadViewFormats[direct_load_kind];
  }
  VkImageFormatListCreateInfo image_format_list_create_info;
  if (view_format_count > 1 && vulkan_device->extensions().ext_1_2_KHR_image_format_list) {
    image_create_info_last->pNext = &image_format_list_create_info;
    image_create_info_last = reinterpret_cast<VkImageCreateInfo*>(&image_format_list_create_info);
    image_format_list_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
    image_format_list_create_info.pNext = nullptr;
    image_format_list_create_info.viewFormatCount = view_format_count;
    image_format_list_create_info.pViewFormats = formats;
  }

  VkImage image;
  VmaAllocation allocation;
  if (VkResult result = CreateTextureImage(vma_allocator_, image_create_info, image, allocation)) {
    device_memory::ReportImageFailure(command_processor_.GetVulkanDevice(),
                                      device_memory::Use::kTexture, image_create_info, result);
    return nullptr;
  }

  std::unique_ptr<VulkanTexture> texture(new VulkanTexture(*this, key, image, allocation));
  if (direct_load_kind >= 0) {
    texture->set_direct_load();
  }
  return texture;
}

bool VulkanTextureCache::CanCreateReplacementTexture(TextureKey key) const {
  // The image's data is uploaded as it is, so the texture must be in the
  // format that data is in, which is the host format of these guest formats
  // unless the device lacks it or the texture's size isn't a multiple of the
  // block size (then the guest data is decompressed on load instead).
  VkFormat native_format;
  switch (key.format) {
    case xenos::TextureFormat::k_DXT1:
      native_format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
      break;
    case xenos::TextureFormat::k_DXT2_3:
      native_format = VK_FORMAT_BC2_UNORM_BLOCK;
      break;
    case xenos::TextureFormat::k_DXT4_5:
      native_format = VK_FORMAT_BC3_UNORM_BLOCK;
      break;
    case xenos::TextureFormat::k_DXN:
      native_format = VK_FORMAT_BC5_UNORM_BLOCK;
      break;
    case xenos::TextureFormat::k_8_8_8_8:
      native_format = VK_FORMAT_R8G8B8A8_UNORM;
      break;
    default:
      return false;
  }
  return !key.signed_separate && GetHostFormatPair(key).format_unsigned.format == native_format;
}

std::unique_ptr<TextureCache::Texture> VulkanTextureCache::CreateReplacementTexture(
    TextureKey key, const texture_replacement::Image& image) {
  if (image.levels.empty() || image.data.empty()) {
    return nullptr;
  }

  // A staging buffer for this texture alone, destroyed once the copies are
  // done (CompletedSubmissionUpdated): a pool would keep the memory of the
  // largest burst of uploads (a level's first frame) for good. The image's
  // levels go in as they are, one after another: every level is a whole
  // number of blocks, so each starts at a multiple of the block size, as
  // copies need.
  VkBufferCreateInfo staging_buffer_create_info = {};
  staging_buffer_create_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  staging_buffer_create_info.size = VkDeviceSize(image.data.size());
  staging_buffer_create_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  staging_buffer_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  VmaAllocationCreateInfo staging_allocation_create_info = {};
  staging_allocation_create_info.flags =
      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
  staging_allocation_create_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
  ReplacementStagingBuffer staging;
  VmaAllocationInfo staging_allocation_info;
  if (vmaCreateBuffer(vma_allocator_, &staging_buffer_create_info,
                      &staging_allocation_create_info, &staging.buffer, &staging.allocation,
                      &staging_allocation_info) != VK_SUCCESS) {
    REXGPU_ERROR("VulkanTextureCache: Failed to create a staging buffer for a replacement texture");
    return nullptr;
  }
  if (!staging_allocation_info.pMappedData) {
    vmaDestroyBuffer(vma_allocator_, staging.buffer, staging.allocation);
    return nullptr;
  }
  std::memcpy(staging_allocation_info.pMappedData, image.data.data(), image.data.size());
  vmaFlushAllocation(vma_allocator_, staging.allocation, 0, VK_WHOLE_SIZE);

  std::unique_ptr<VulkanTexture> texture =
      CreateVulkanTexture(key, image.width, image.height, uint32_t(image.levels.size()));
  if (!texture) {
    vmaDestroyBuffer(vma_allocator_, staging.buffer, staging.allocation);
    return nullptr;
  }

  // Like a texture loaded from guest memory: all levels to the transfer
  // destination layout, copied to, and RequestTextures moves it to the sampled
  // usage.
  texture->MarkAsUsed();
  VulkanTexture::Usage old_usage = texture->SetUsage(VulkanTexture::Usage::kTransferDestination);
  VkPipelineStageFlags src_stage_mask, dst_stage_mask;
  VkAccessFlags src_access_mask, dst_access_mask;
  VkImageLayout old_layout, new_layout;
  GetTextureUsageMasks(old_usage, src_stage_mask, src_access_mask, old_layout);
  GetTextureUsageMasks(VulkanTexture::Usage::kTransferDestination, dst_stage_mask,
                       dst_access_mask, new_layout);
  command_processor_.PushImageMemoryBarrier(texture->image(),
                                            ui::vulkan::util::InitializeSubresourceRange(),
                                            src_stage_mask, dst_stage_mask, src_access_mask,
                                            dst_access_mask, old_layout, new_layout);
  command_processor_.SubmitBarriers(true);
  VkBufferImageCopy* copy_regions =
      command_processor_.deferred_command_buffer().CmdCopyBufferToImageEmplace(
          staging.buffer, texture->image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          uint32_t(image.levels.size()));
  for (uint32_t level_index = 0; level_index < uint32_t(image.levels.size()); ++level_index) {
    const texture_replacement::Image::Level& level = image.levels[level_index];
    VkBufferImageCopy& copy_region = copy_regions[level_index];
    copy_region.bufferOffset = VkDeviceSize(level.offset);
    // Rows of blocks without padding.
    copy_region.bufferRowLength = 0;
    copy_region.bufferImageHeight = 0;
    copy_region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy_region.imageSubresource.mipLevel = level_index;
    copy_region.imageSubresource.baseArrayLayer = 0;
    copy_region.imageSubresource.layerCount = 1;
    copy_region.imageOffset.x = 0;
    copy_region.imageOffset.y = 0;
    copy_region.imageOffset.z = 0;
    copy_region.imageExtent.width = level.width;
    copy_region.imageExtent.height = level.height;
    copy_region.imageExtent.depth = 1;
  }
  staging.submission_index = command_processor_.GetCurrentSubmission();
  replacement_staging_buffers_.push_back(staging);
  return texture;
}

bool VulkanTextureCache::LoadTextureDataFromResidentMemoryImpl(Texture& texture, bool load_base,
                                                               bool load_mips) {
  VulkanTexture& vulkan_texture = static_cast<VulkanTexture&>(texture);
  // The graphics card's time for the load counts as texture loads.
  VulkanCommandProcessor::ScopedGpuSection texture_section(command_processor_,
                                                           GpuSection::kTextureLoads);
  // Loaded as the guest memory has it (vulkan_resolve_into_textures may have
  // stored red and blue the other way before).
  if (load_base && vulkan_texture.red_blue_swapped()) {
    vulkan_texture.set_red_blue_swapped(false);
    RebindTexture(vulkan_texture);
  }
  TextureKey texture_key = vulkan_texture.key();

  // Get the pipeline.
  const HostFormatPair& host_format_pair = GetHostFormatPair(texture_key);
  bool host_format_is_signed;
  if (IsSignedVersionSeparateForFormat(texture_key)) {
    host_format_is_signed = bool(texture_key.signed_separate);
  } else {
    host_format_is_signed = host_format_pair.format_unsigned.load_shader == kLoadShaderIndexUnknown;
  }
  const HostFormat& host_format =
      host_format_is_signed ? host_format_pair.format_signed : host_format_pair.format_unsigned;
  LoadShaderIndex load_shader = host_format.load_shader;
  if (load_shader == kLoadShaderIndexUnknown) {
    return false;
  }
  VkPipeline pipeline = texture_key.scaled_resolve ? load_pipelines_scaled_[load_shader]
                                                   : load_pipelines_[load_shader];
  if (pipeline == VK_NULL_HANDLE) {
    return false;
  }
  const LoadShaderInfo& load_shader_info = GetLoadShaderInfo(load_shader);
  LoadShaderIndex load_shader_float_convert = kLoadShaderIndexUnknown;
  if (host_format.format == VK_FORMAT_R16G16B16A16_SFLOAT) {
    switch (load_shader) {
      case kLoadShaderIndexR10G11B11ToRGBA16:
      case kLoadShaderIndexR11G11B10ToRGBA16:
        load_shader_float_convert = kLoadShaderIndexRGBA16UNormToFloat;
        break;
      case kLoadShaderIndexR10G11B11ToRGBA16SNorm:
      case kLoadShaderIndexR11G11B10ToRGBA16SNorm:
        load_shader_float_convert = kLoadShaderIndexRGBA16SNormToFloat;
        break;
      default:
        break;
    }
  }
  const LoadShaderInfo* load_shader_info_float_convert = nullptr;
  VkPipeline pipeline_float_convert = VK_NULL_HANDLE;
  if (load_shader_float_convert != kLoadShaderIndexUnknown) {
    pipeline_float_convert = texture_key.scaled_resolve
                                 ? load_pipelines_scaled_[load_shader_float_convert]
                                 : load_pipelines_[load_shader_float_convert];
    if (pipeline_float_convert == VK_NULL_HANDLE) {
      return false;
    }
    load_shader_info_float_convert = &GetLoadShaderInfo(load_shader_float_convert);
  }

  // vulkan_texture_load_direct: the base straight into the image. A packed
  // base (a small texture in a mip tail) goes through the scratch buffer.
  // With vulkan_texture_load_direct_verify, the load is also done through the
  // scratch buffer below, after the direct one, so the image ends up with the
  // usual result, and both are read back for CompareDirectLoadVerification.
  bool direct_load_verify = false;
  if (vulkan_texture.direct_load() && load_base && pipeline_float_convert == VK_NULL_HANDLE &&
      vulkan_texture.guest_layout().packed_level != 0 &&
      (load_shader == kLoadShaderIndex32bpb || load_shader == kLoadShaderIndex64bpb)) {
    DirectLoadKind direct_load_kind =
        load_shader == kLoadShaderIndex32bpb ? kDirectLoad32bpb : kDirectLoad64bpb;
    if (int32_t(direct_load_verifications_in_frame_) <
        REXCVAR_GET(vulkan_texture_load_direct_verify)) {
      if (LoadTextureDataDirect(vulkan_texture, direct_load_kind, load_shader_info)) {
        ++direct_load_verifications_in_frame_;
        direct_load_verify = ReadBackDirectLoadVerification(
            vulkan_texture, direct_load_kind == kDirectLoad32bpb ? 4 : 8, 1);
      }
    } else if (LoadTextureDataDirect(vulkan_texture, direct_load_kind, load_shader_info)) {
      return true;
    }
  }
  // The buffers of a verification whose second half isn't recorded (a failure
  // below) are freed with it once the submission is done, not compared.
  struct DirectLoadVerificationScope {
    VulkanTextureCache& cache;
    bool active;
    ~DirectLoadVerificationScope() {
      if (!active) {
        return;
      }
      cache.direct_load_verification_pending_.submission_index =
          cache.command_processor_.GetCurrentSubmission();
      cache.direct_load_verifications_.push_back(cache.direct_load_verification_pending_);
      cache.direct_load_verification_pending_ = DirectLoadVerification();
    }
  } direct_load_verification_scope{*this, direct_load_verify};

  // Get the guest layout.
  const texture_util::TextureGuestLayout& guest_layout = vulkan_texture.guest_layout();
  xenos::DataDimension dimension = texture_key.dimension;
  bool is_3d = dimension == xenos::DataDimension::k3D;
  bool is_3d_tiling = is_3d || vulkan_texture.force_load_3d_tiling();
  uint32_t width = texture_key.GetWidth();
  uint32_t height = texture_key.GetHeight();
  uint32_t depth_or_array_size = texture_key.GetDepthOrArraySize();
  uint32_t depth = is_3d ? depth_or_array_size : 1;
  uint32_t array_size = is_3d ? 1 : depth_or_array_size;
  xenos::TextureFormat guest_format = texture_key.format;
  const FormatInfo* guest_format_info = FormatInfo::Get(guest_format);
  uint32_t block_width = guest_format_info->block_width;
  uint32_t block_height = guest_format_info->block_height;
  uint32_t bytes_per_block = guest_format_info->bytes_per_block();
  uint32_t level_first = load_base ? 0 : 1;
  uint32_t level_last = load_mips ? texture_key.mip_max_level : 0;
  assert_true(level_first <= level_last);
  uint32_t level_packed = guest_layout.packed_level;
  uint32_t level_stored_first = std::min(level_first, level_packed);
  uint32_t level_stored_last = std::min(level_last, level_packed);
  uint32_t texture_resolution_scale_x = texture_key.scaled_resolve ? draw_resolution_scale_x() : 1;
  uint32_t texture_resolution_scale_y = texture_key.scaled_resolve ? draw_resolution_scale_y() : 1;

  // The loop counter can mean two things depending on whether the packed mip
  // tail is stored as mip 0, because in this case, it would be ambiguous since
  // both the base and the mips would be on "level 0", but loaded using separate
  // layouts.
  uint32_t loop_level_first, loop_level_last;
  if (level_packed == 0) {
    // Packed mip tail is the level 0 - may need to load mip tails for the base,
    // the mips, or both.
    // Loop iteration 0 - base packed mip tail.
    // Loop iteration 1 - mips packed mip tail.
    loop_level_first = uint32_t(level_first != 0);
    loop_level_last = uint32_t(level_last != 0);
  } else {
    // Packed mip tail is not the level 0.
    // Loop iteration is the actual level being loaded.
    loop_level_first = level_stored_first;
    loop_level_last = level_stored_last;
  }

  // Get the host layout and the buffer.
  uint32_t host_block_width = host_format.block_compressed ? block_width : 1;
  uint32_t host_block_height = host_format.block_compressed ? block_height : 1;
  uint32_t host_x_blocks_per_thread = UINT32_C(1)
                                      << load_shader_info.guest_x_blocks_per_thread_log2;
  if (!host_format.block_compressed) {
    // Decompressing guest blocks.
    host_x_blocks_per_thread *= block_width;
  }
  VkDeviceSize host_buffer_size = 0;
  struct HostLayout {
    VkDeviceSize offset_bytes;
    VkDeviceSize slice_size_bytes;
    uint32_t x_pitch_blocks;
    uint32_t y_pitch_blocks;
  };
  HostLayout host_layout_base;
  // Indexing is the same as for guest stored mips:
  // 1...min(level_last, level_packed) if level_packed is not 0, or only 0 if
  // level_packed == 0.
  HostLayout host_layout_mips[xenos::kTextureMaxMips];
  for (uint32_t loop_level = loop_level_first; loop_level <= loop_level_last; ++loop_level) {
    bool is_base = loop_level == 0;
    uint32_t level = (level_packed == 0) ? 0 : loop_level;
    HostLayout& level_host_layout = is_base ? host_layout_base : host_layout_mips[level];
    level_host_layout.offset_bytes = host_buffer_size;
    uint32_t level_guest_x_extent_texels_unscaled;
    uint32_t level_guest_y_extent_texels_unscaled;
    uint32_t level_guest_z_extent_texels;
    if (level == level_packed) {
      // Loading the packed tail for the base or the mips - load the whole tail
      // to copy regions out of it.
      const texture_util::TextureGuestLayout::Level& guest_layout_packed =
          is_base ? guest_layout.base : guest_layout.mips[level];
      level_guest_x_extent_texels_unscaled = guest_layout_packed.x_extent_blocks * block_width;
      level_guest_y_extent_texels_unscaled = guest_layout_packed.y_extent_blocks * block_height;
      level_guest_z_extent_texels = guest_layout_packed.z_extent;
    } else {
      level_guest_x_extent_texels_unscaled = std::max(width >> level, UINT32_C(1));
      level_guest_y_extent_texels_unscaled = std::max(height >> level, UINT32_C(1));
      level_guest_z_extent_texels = std::max(depth >> level, UINT32_C(1));
    }
    level_host_layout.x_pitch_blocks =
        rex::round_up((level_guest_x_extent_texels_unscaled * texture_resolution_scale_x +
                       (host_block_width - 1)) /
                          host_block_width,
                      host_x_blocks_per_thread);
    level_host_layout.y_pitch_blocks =
        (level_guest_y_extent_texels_unscaled * texture_resolution_scale_y +
         (host_block_height - 1)) /
        host_block_height;
    level_host_layout.slice_size_bytes =
        VkDeviceSize(load_shader_info.bytes_per_host_block) * level_host_layout.x_pitch_blocks *
        level_host_layout.y_pitch_blocks * level_guest_z_extent_texels;
    host_buffer_size += level_host_layout.slice_size_bytes * array_size;
  }
  VulkanCommandProcessor::ScratchBufferAcquisition scratch_buffer_acquisition(
      command_processor_.AcquireScratchGpuBuffer(
          host_buffer_size, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT));
  VkBuffer scratch_buffer = scratch_buffer_acquisition.buffer();
  if (scratch_buffer == VK_NULL_HANDLE) {
    return false;
  }

  // Begin loading.
  // TODO(Triang3l): Going from one descriptor to another on per-array-layer
  // or even per-8-depth-slices level to stay within maxStorageBufferRange.
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  VulkanSharedMemory& vulkan_shared_memory = static_cast<VulkanSharedMemory&>(shared_memory());
  // Bind the whole shared memory buffer persistently when possible (passing the
  // texture's byte offset via guest_offset) instead of allocating and writing
  // per-load source descriptors. Scaled resolve textures read from separate
  // scaled buffers, so they always use transient descriptors.
  const bool use_persistent_source =
      shared_memory_persistent_descriptor_set_ != VK_NULL_HANDLE && !texture_key.scaled_resolve;
  std::array<VkWriteDescriptorSet, 3> write_descriptor_sets;
  uint32_t write_descriptor_set_count = 0;
  VkDescriptorSet descriptor_set_dest = command_processor_.AllocateSingleTransientDescriptor(
      VulkanCommandProcessor::SingleTransientDescriptorLayout ::kStorageBufferCompute);
  if (!descriptor_set_dest) {
    return false;
  }
  VkDescriptorBufferInfo write_descriptor_set_dest_buffer_info;
  {
    write_descriptor_set_dest_buffer_info.buffer = scratch_buffer;
    write_descriptor_set_dest_buffer_info.offset = 0;
    write_descriptor_set_dest_buffer_info.range = host_buffer_size;
    VkWriteDescriptorSet& write_descriptor_set_dest =
        write_descriptor_sets[write_descriptor_set_count++];
    write_descriptor_set_dest.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write_descriptor_set_dest.pNext = nullptr;
    write_descriptor_set_dest.dstSet = descriptor_set_dest;
    write_descriptor_set_dest.dstBinding = 0;
    write_descriptor_set_dest.dstArrayElement = 0;
    write_descriptor_set_dest.descriptorCount = 1;
    write_descriptor_set_dest.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write_descriptor_set_dest.pImageInfo = nullptr;
    write_descriptor_set_dest.pBufferInfo = &write_descriptor_set_dest_buffer_info;
    write_descriptor_set_dest.pTexelBufferView = nullptr;
  }
  // TODO(Triang3l): Scaled resolve buffer bindings.
  // Align (primarily the last row of linear textures and packed mip tails)
  // because shaders use up to 16-byte loads for multiple blocks at once.
  constexpr uint32_t kSourceLengthAlignmentLog2 = 4;
  constexpr uint32_t source_length_alignment = UINT32_C(1) << kSourceLengthAlignmentLog2;
  VkDescriptorSet descriptor_set_source_base = VK_NULL_HANDLE;
  VkDescriptorSet descriptor_set_source_mips = VK_NULL_HANDLE;
  VkDescriptorBufferInfo write_descriptor_set_source_base_buffer_info;
  VkDescriptorBufferInfo write_descriptor_set_source_mips_buffer_info;
  if (level_first == 0) {
    if (use_persistent_source) {
      descriptor_set_source_base = shared_memory_persistent_descriptor_set_;
    } else {
      descriptor_set_source_base = command_processor_.AllocateSingleTransientDescriptor(
          VulkanCommandProcessor::SingleTransientDescriptorLayout ::kStorageBufferCompute);
      if (!descriptor_set_source_base) {
        return false;
      }
    }
    uint32_t source_base_start_unscaled = texture_key.base_page << 12;
    uint64_t source_base_start;
    uint64_t source_base_range;
    if (texture_key.scaled_resolve) {
      // For scaled textures, read from scaled resolve buffers.
      uint32_t guest_size = vulkan_texture.GetGuestBaseSize();
      if (!EnsureScaledResolveMemoryCommitted(source_base_start_unscaled, guest_size) ||
          !MakeScaledResolveRangeCurrent(source_base_start_unscaled, guest_size)) {
        REXGPU_ERROR(
            "Scaled resolve texture load: Failed to make the scaled range current for "
            "the base at 0x{:08X}",
            source_base_start_unscaled);
        return false;
      }
      VkBuffer scaled_buffer = GetCurrentScaledResolveBuffer();
      if (scaled_buffer == VK_NULL_HANDLE) {
        REXGPU_ERROR(
            "Scaled resolve texture load: Failed to get the current scaled buffer for the "
            "base at 0x{:08X}",
            source_base_start_unscaled);
        return false;
      }
      uint32_t draw_resolution_scale_area = draw_resolution_scale_x() * draw_resolution_scale_y();
      source_base_start = uint64_t(source_base_start_unscaled) * draw_resolution_scale_area -
                          GetCurrentScaledResolveBufferBaseOffset();
      // Align because shaders use up to 16-byte loads for multiple blocks at
      // once.
      source_base_range =
          rex::align(uint64_t(guest_size) * draw_resolution_scale_area, uint64_t(16));
      write_descriptor_set_source_base_buffer_info.buffer = scaled_buffer;
    } else {
      source_base_start = source_base_start_unscaled;
      source_base_range = rex::align(uint64_t(vulkan_texture.GetGuestBaseSize()),
                                     uint64_t(source_length_alignment));
      if (source_base_range > uint64_t(SharedMemory::kBufferSize) - source_base_start) {
        return false;
      }
      write_descriptor_set_source_base_buffer_info.buffer = vulkan_shared_memory.buffer();
    }
    write_descriptor_set_source_base_buffer_info.offset = source_base_start;
    write_descriptor_set_source_base_buffer_info.range = source_base_range;
    if (!use_persistent_source) {
      VkWriteDescriptorSet& write_descriptor_set_source_base =
          write_descriptor_sets[write_descriptor_set_count++];
      write_descriptor_set_source_base.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      write_descriptor_set_source_base.pNext = nullptr;
      write_descriptor_set_source_base.dstSet = descriptor_set_source_base;
      write_descriptor_set_source_base.dstBinding = 0;
      write_descriptor_set_source_base.dstArrayElement = 0;
      write_descriptor_set_source_base.descriptorCount = 1;
      write_descriptor_set_source_base.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      write_descriptor_set_source_base.pImageInfo = nullptr;
      write_descriptor_set_source_base.pBufferInfo = &write_descriptor_set_source_base_buffer_info;
      write_descriptor_set_source_base.pTexelBufferView = nullptr;
    }
  }
  if (level_last != 0) {
    if (use_persistent_source) {
      descriptor_set_source_mips = shared_memory_persistent_descriptor_set_;
    } else {
      descriptor_set_source_mips = command_processor_.AllocateSingleTransientDescriptor(
          VulkanCommandProcessor::SingleTransientDescriptorLayout ::kStorageBufferCompute);
      if (!descriptor_set_source_mips) {
        return false;
      }
    }
    uint32_t source_mips_start_unscaled = texture_key.mip_page << 12;
    uint64_t source_mips_start;
    uint64_t source_mips_range;
    if (texture_key.scaled_resolve) {
      // For scaled textures, read from scaled resolve buffers.
      uint32_t guest_size = vulkan_texture.GetGuestMipsSize();
      if (!EnsureScaledResolveMemoryCommitted(source_mips_start_unscaled, guest_size) ||
          !MakeScaledResolveRangeCurrent(source_mips_start_unscaled, guest_size)) {
        REXGPU_ERROR(
            "Scaled resolve texture load: Failed to make the scaled range current for "
            "the mips at 0x{:08X}",
            source_mips_start_unscaled);
        return false;
      }
      VkBuffer scaled_buffer = GetCurrentScaledResolveBuffer();
      if (scaled_buffer == VK_NULL_HANDLE) {
        REXGPU_ERROR(
            "Scaled resolve texture load: Failed to get the current scaled buffer for the "
            "mips at 0x{:08X}",
            source_mips_start_unscaled);
        return false;
      }
      uint32_t draw_resolution_scale_area = draw_resolution_scale_x() * draw_resolution_scale_y();
      source_mips_start = uint64_t(source_mips_start_unscaled) * draw_resolution_scale_area -
                          GetCurrentScaledResolveBufferBaseOffset();
      // Align because shaders use up to 16-byte loads for multiple blocks at
      // once.
      source_mips_range =
          rex::align(uint64_t(guest_size) * draw_resolution_scale_area, uint64_t(16));
      write_descriptor_set_source_mips_buffer_info.buffer = scaled_buffer;
    } else {
      source_mips_start = source_mips_start_unscaled;
      source_mips_range = rex::align(uint64_t(vulkan_texture.GetGuestMipsSize()),
                                     uint64_t(source_length_alignment));
      if (source_mips_range > uint64_t(SharedMemory::kBufferSize) - source_mips_start) {
        return false;
      }
      write_descriptor_set_source_mips_buffer_info.buffer = vulkan_shared_memory.buffer();
    }
    write_descriptor_set_source_mips_buffer_info.offset = source_mips_start;
    write_descriptor_set_source_mips_buffer_info.range = source_mips_range;
    if (!use_persistent_source) {
      VkWriteDescriptorSet& write_descriptor_set_source_mips =
          write_descriptor_sets[write_descriptor_set_count++];
      write_descriptor_set_source_mips.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      write_descriptor_set_source_mips.pNext = nullptr;
      write_descriptor_set_source_mips.dstSet = descriptor_set_source_mips;
      write_descriptor_set_source_mips.dstBinding = 0;
      write_descriptor_set_source_mips.dstArrayElement = 0;
      write_descriptor_set_source_mips.descriptorCount = 1;
      write_descriptor_set_source_mips.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      write_descriptor_set_source_mips.pImageInfo = nullptr;
      write_descriptor_set_source_mips.pBufferInfo = &write_descriptor_set_source_mips_buffer_info;
      write_descriptor_set_source_mips.pTexelBufferView = nullptr;
    }
  }
  if (write_descriptor_set_count) {
    dfn.vkUpdateDescriptorSets(device, write_descriptor_set_count, write_descriptor_sets.data(), 0,
                               nullptr);
  }
  // The scaled resolve buffers are made visible to compute shader reads by the
  // barrier after each resolve.
  vulkan_shared_memory.Use(VulkanSharedMemory::Usage::kRead);

  // Submit the copy buffer population commands.

  DeferredCommandBuffer& command_buffer = command_processor_.deferred_command_buffer();

  command_processor_.BindExternalComputePipeline(pipeline);

  command_buffer.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, load_pipeline_layout_,
                                         kLoadDescriptorSetIndexDestination, 1,
                                         &descriptor_set_dest, 0, nullptr);

  VkDescriptorSet descriptor_set_source_current = VK_NULL_HANDLE;

  LoadConstants load_constants;
  // 3 bits for each.
  assert_true(texture_resolution_scale_x <= 7);
  assert_true(texture_resolution_scale_y <= 7);
  load_constants.is_tiled_3d_endian_scale =
      uint32_t(texture_key.tiled) | (uint32_t(is_3d_tiling) << 1) |
      (uint32_t(texture_key.endianness) << 2) | (texture_resolution_scale_x << 4) |
      (texture_resolution_scale_y << 7);

  uint32_t guest_x_blocks_per_group_log2 = load_shader_info.GetGuestXBlocksPerGroupLog2();
  for (uint32_t loop_level = loop_level_first; loop_level <= loop_level_last; ++loop_level) {
    bool is_base = loop_level == 0;
    uint32_t level = (level_packed == 0) ? 0 : loop_level;

    VkDescriptorSet descriptor_set_source =
        is_base ? descriptor_set_source_base : descriptor_set_source_mips;
    if (descriptor_set_source_current != descriptor_set_source) {
      descriptor_set_source_current = descriptor_set_source;
      command_buffer.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, load_pipeline_layout_,
                                             kLoadDescriptorSetIndexSource, 1,
                                             &descriptor_set_source, 0, nullptr);
    }

    // With the whole buffer bound persistently, guest_offset is relative to the
    // buffer origin. With a per-load source descriptor, it's already offset to
    // the texture's base or mip page, so it stays relative to that.
    load_constants.guest_offset =
        use_persistent_source ? ((is_base ? texture_key.base_page : texture_key.mip_page) << 12)
                              : 0;
    if (!is_base) {
      load_constants.guest_offset += guest_layout.mip_offsets_bytes[level] *
                                     (texture_resolution_scale_x * texture_resolution_scale_y);
    }
    const texture_util::TextureGuestLayout::Level& level_guest_layout =
        is_base ? guest_layout.base : guest_layout.mips[level];
    load_constants.guest_pitch_aligned = level_guest_layout.row_pitch_bytes / bytes_per_block;
    load_constants.guest_z_stride_block_rows_aligned = level_guest_layout.z_slice_stride_block_rows;
    assert_true(!is_3d_tiling || !(load_constants.guest_z_stride_block_rows_aligned &
                                   (xenos::kTextureTileWidthHeight - 1)));

    uint32_t level_width, level_height, level_depth;
    if (level == level_packed) {
      // This is the packed mip tail, containing not only the specified level,
      // but also other levels at different offsets - load the entire needed
      // extents.
      level_width = level_guest_layout.x_extent_blocks * block_width;
      level_height = level_guest_layout.y_extent_blocks * block_height;
      level_depth = level_guest_layout.z_extent;
    } else {
      level_width = std::max(width >> level, UINT32_C(1));
      level_height = std::max(height >> level, UINT32_C(1));
      level_depth = std::max(depth >> level, UINT32_C(1));
    }
    load_constants.size_blocks[0] =
        (level_width + (block_width - 1)) / block_width * texture_resolution_scale_x;
    load_constants.size_blocks[1] =
        (level_height + (block_height - 1)) / block_height * texture_resolution_scale_y;
    load_constants.size_blocks[2] = level_depth;
    load_constants.height_texels = level_height;

    uint32_t group_count_x =
        (load_constants.size_blocks[0] + ((UINT32_C(1) << guest_x_blocks_per_group_log2) - 1)) >>
        guest_x_blocks_per_group_log2;
    uint32_t group_count_y =
        (load_constants.size_blocks[1] + ((UINT32_C(1) << kLoadGuestYBlocksPerGroupLog2) - 1)) >>
        kLoadGuestYBlocksPerGroupLog2;

    // TODO(Triang3l): host_offset relative to the storage buffer origin.
    const HostLayout& level_host_layout = is_base ? host_layout_base : host_layout_mips[level];
    load_constants.host_offset = uint32_t(level_host_layout.offset_bytes);
    load_constants.host_pitch =
        load_shader_info.bytes_per_host_block * level_host_layout.x_pitch_blocks;

    command_buffer.CmdVkPushConstants(load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                      sizeof(load_constants), &load_constants);

    uint32_t level_array_slice_stride_bytes_scaled =
        level_guest_layout.array_slice_stride_bytes *
        (texture_resolution_scale_x * texture_resolution_scale_y);
    for (uint32_t slice = 0; slice < array_size; ++slice) {
      if (slice != 0) {
        command_buffer.CmdVkPushConstants(load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                          offsetof(LoadConstants, guest_offset),
                                          sizeof(load_constants.guest_offset),
                                          &load_constants.guest_offset);
        command_buffer.CmdVkPushConstants(load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                          offsetof(LoadConstants, host_offset),
                                          sizeof(load_constants.host_offset),
                                          &load_constants.host_offset);
      }
      command_processor_.SubmitBarriers(true);
      command_buffer.CmdVkDispatch(group_count_x, group_count_y, load_constants.size_blocks[2]);
      load_constants.guest_offset += level_array_slice_stride_bytes_scaled;
      load_constants.host_offset += uint32_t(level_host_layout.slice_size_bytes);
    }
  }

  if (pipeline_float_convert != VK_NULL_HANDLE) {
    assert_not_null(load_shader_info_float_convert);
    static std::array<uint8_t, 64> float_fallback_log_mask = {};
    uint8_t float_fallback_log_bit = host_format_is_signed ? uint8_t(1 << 1) : uint8_t(1 << 0);
    uint8_t& float_fallback_log_state = float_fallback_log_mask[uint32_t(texture_key.format)];
    if ((float_fallback_log_state & float_fallback_log_bit) == 0) {
      float_fallback_log_state |= float_fallback_log_bit;
      REXGPU_INFO("VulkanTextureCache: Using two-pass float fallback for format {} ({})",
                  FormatInfo::Get(texture_key.format)->name,
                  host_format_is_signed ? "signed" : "unsigned");
    }
    // Make the normalized intermediate data visible for conversion and keep it
    // writable for in-place conversion to float16.
    command_processor_.PushBufferMemoryBarrier(
        scratch_buffer, 0, VK_WHOLE_SIZE,
        scratch_buffer_acquisition.SetStageMask(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT),
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        scratch_buffer_acquisition.SetAccessMask(VK_ACCESS_SHADER_READ_BIT |
                                                 VK_ACCESS_SHADER_WRITE_BIT),
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    command_processor_.BindExternalComputePipeline(pipeline_float_convert);
    command_buffer.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, load_pipeline_layout_,
                                           kLoadDescriptorSetIndexDestination, 1,
                                           &descriptor_set_dest, 0, nullptr);
    command_buffer.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, load_pipeline_layout_,
                                           kLoadDescriptorSetIndexSource, 1, &descriptor_set_dest,
                                           0, nullptr);

    LoadConstants load_constants_float_convert;
    // Linear source and destination in the same scratch buffer, 1x1 scaling.
    load_constants_float_convert.is_tiled_3d_endian_scale =
        (uint32_t(is_3d) << 1) | (UINT32_C(1) << 4) | (UINT32_C(1) << 7);
    uint32_t guest_x_blocks_per_group_log2_float_convert =
        load_shader_info_float_convert->GetGuestXBlocksPerGroupLog2();

    for (uint32_t loop_level = loop_level_first; loop_level <= loop_level_last; ++loop_level) {
      bool is_base = loop_level == 0;
      uint32_t level = (level_packed == 0) ? 0 : loop_level;

      const texture_util::TextureGuestLayout::Level& level_guest_layout =
          is_base ? guest_layout.base : guest_layout.mips[level];
      uint32_t level_width, level_height, level_depth;
      if (level == level_packed) {
        level_width = level_guest_layout.x_extent_blocks * block_width;
        level_height = level_guest_layout.y_extent_blocks * block_height;
        level_depth = level_guest_layout.z_extent;
      } else {
        level_width = std::max(width >> level, UINT32_C(1));
        level_height = std::max(height >> level, UINT32_C(1));
        level_depth = std::max(depth >> level, UINT32_C(1));
      }
      load_constants_float_convert.size_blocks[0] =
          (level_width + (block_width - 1)) / block_width * texture_resolution_scale_x;
      load_constants_float_convert.size_blocks[1] =
          (level_height + (block_height - 1)) / block_height * texture_resolution_scale_y;
      load_constants_float_convert.size_blocks[2] = level_depth;
      load_constants_float_convert.height_texels = level_height;

      uint32_t group_count_x =
          (load_constants_float_convert.size_blocks[0] +
           ((UINT32_C(1) << guest_x_blocks_per_group_log2_float_convert) - 1)) >>
          guest_x_blocks_per_group_log2_float_convert;
      uint32_t group_count_y = (load_constants_float_convert.size_blocks[1] +
                                ((UINT32_C(1) << kLoadGuestYBlocksPerGroupLog2) - 1)) >>
                               kLoadGuestYBlocksPerGroupLog2;

      const HostLayout& level_host_layout = is_base ? host_layout_base : host_layout_mips[level];
      load_constants_float_convert.guest_offset = uint32_t(level_host_layout.offset_bytes);
      // In 16_16_16_16 blocks of the first pass's output, like the host pitch.
      load_constants_float_convert.guest_pitch_aligned = level_host_layout.x_pitch_blocks;
      load_constants_float_convert.guest_z_stride_block_rows_aligned =
          level_host_layout.y_pitch_blocks;
      load_constants_float_convert.host_offset = uint32_t(level_host_layout.offset_bytes);
      load_constants_float_convert.host_pitch =
          load_shader_info_float_convert->bytes_per_host_block * level_host_layout.x_pitch_blocks;

      command_buffer.CmdVkPushConstants(load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                        sizeof(load_constants_float_convert),
                                        &load_constants_float_convert);

      uint32_t level_array_slice_stride_bytes = uint32_t(level_host_layout.slice_size_bytes);
      for (uint32_t slice = 0; slice < array_size; ++slice) {
        if (slice != 0) {
          command_buffer.CmdVkPushConstants(load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                            offsetof(LoadConstants, guest_offset),
                                            sizeof(load_constants_float_convert.guest_offset),
                                            &load_constants_float_convert.guest_offset);
          command_buffer.CmdVkPushConstants(load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                            offsetof(LoadConstants, host_offset),
                                            sizeof(load_constants_float_convert.host_offset),
                                            &load_constants_float_convert.host_offset);
        }
        command_processor_.SubmitBarriers(true);
        command_buffer.CmdVkDispatch(group_count_x, group_count_y,
                                     load_constants_float_convert.size_blocks[2]);
        load_constants_float_convert.guest_offset += level_array_slice_stride_bytes;
        load_constants_float_convert.host_offset += level_array_slice_stride_bytes;
      }
    }
  }

  // Submit copying from the copy buffer to the host texture.
  command_processor_.PushBufferMemoryBarrier(
      scratch_buffer, 0, VK_WHOLE_SIZE,
      scratch_buffer_acquisition.SetStageMask(VK_PIPELINE_STAGE_TRANSFER_BIT),
      VK_PIPELINE_STAGE_TRANSFER_BIT,
      scratch_buffer_acquisition.SetAccessMask(VK_ACCESS_TRANSFER_READ_BIT),
      VK_ACCESS_TRANSFER_READ_BIT);
  vulkan_texture.MarkAsUsed();
  VulkanTexture::Usage texture_old_usage =
      vulkan_texture.SetUsage(VulkanTexture::Usage::kTransferDestination);
  if (texture_old_usage != VulkanTexture::Usage::kTransferDestination) {
    VkPipelineStageFlags texture_src_stage_mask, texture_dst_stage_mask;
    VkAccessFlags texture_src_access_mask, texture_dst_access_mask;
    VkImageLayout texture_old_layout, texture_new_layout;
    GetTextureUsageMasks(texture_old_usage, texture_src_stage_mask, texture_src_access_mask,
                         texture_old_layout);
    GetTextureUsageMasks(VulkanTexture::Usage::kTransferDestination, texture_dst_stage_mask,
                         texture_dst_access_mask, texture_new_layout);
    command_processor_.PushImageMemoryBarrier(
        vulkan_texture.image(), ui::vulkan::util::InitializeSubresourceRange(),
        texture_src_stage_mask, texture_dst_stage_mask, texture_src_access_mask,
        texture_dst_access_mask, texture_old_layout, texture_new_layout);
  } else {
    // Same layout/usage but another upload may have written the image earlier in this submission -
    // emit a TRANSFER_WRITE -> TRANSFER_WRITE barrier so the next CmdCopyBufferToImage is ordered
    // after any prior copy. Its source and destination masks are equal, so it must not be skipped
    // as a no-op.
    command_processor_.PushImageMemoryBarrier(
        vulkan_texture.image(), ui::vulkan::util::InitializeSubresourceRange(),
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, false);
  }
  command_processor_.SubmitBarriers(true);
  VkBufferImageCopy* copy_regions = command_buffer.CmdCopyBufferToImageEmplace(
      scratch_buffer, vulkan_texture.image(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      level_last - level_first + 1);
  for (uint32_t level = level_first; level <= level_last; ++level) {
    VkBufferImageCopy& copy_region = copy_regions[level - level_first];
    const HostLayout& level_host_layout =
        level != 0 ? host_layout_mips[std::min(level, level_packed)] : host_layout_base;
    copy_region.bufferOffset = level_host_layout.offset_bytes;
    if (level >= level_packed) {
      uint32_t level_offset_blocks_x, level_offset_blocks_y, level_offset_z;
      texture_util::GetPackedMipOffset(width, height, depth, guest_format, level,
                                       level_offset_blocks_x, level_offset_blocks_y,
                                       level_offset_z);
      uint32_t level_offset_host_blocks_x = texture_resolution_scale_x * level_offset_blocks_x;
      uint32_t level_offset_host_blocks_y = texture_resolution_scale_y * level_offset_blocks_y;
      if (!host_format.block_compressed) {
        level_offset_host_blocks_x *= block_width;
        level_offset_host_blocks_y *= block_height;
      }
      copy_region.bufferOffset +=
          load_shader_info.bytes_per_host_block *
          (level_offset_host_blocks_x +
           level_host_layout.x_pitch_blocks *
               (level_offset_host_blocks_y +
                level_host_layout.y_pitch_blocks * VkDeviceSize(level_offset_z)));
    }
    copy_region.bufferRowLength = level_host_layout.x_pitch_blocks * host_block_width;
    copy_region.bufferImageHeight = level_host_layout.y_pitch_blocks * host_block_height;
    copy_region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy_region.imageSubresource.mipLevel = level;
    copy_region.imageSubresource.baseArrayLayer = 0;
    copy_region.imageSubresource.layerCount = array_size;
    copy_region.imageOffset.x = 0;
    copy_region.imageOffset.y = 0;
    copy_region.imageOffset.z = 0;
    // The image mip is scale-then-reduce (max((dim*scale)>>level,1)) while the
    // buffer footprint (bufferRowLength/bufferImageHeight) is
    // reduce-then-scale, so for the deepest mips of scaled textures the mip can
    // be a row or column larger than the buffer holds. Clamp the copy extent to
    // the footprint so the GPU never reads past the buffer.
    copy_region.imageExtent.width =
        std::min(std::max((width * texture_resolution_scale_x) >> level, UINT32_C(1)),
                 copy_region.bufferRowLength);
    copy_region.imageExtent.height =
        std::min(std::max((height * texture_resolution_scale_y) >> level, UINT32_C(1)),
                 copy_region.bufferImageHeight);
    copy_region.imageExtent.depth = std::max(depth >> level, UINT32_C(1));
  }

  if (direct_load_verify) {
    ReadBackDirectLoadVerification(vulkan_texture,
                                   load_shader == kLoadShaderIndex32bpb ? 4 : 8, 0);
  }

  return true;
}

void VulkanTextureCache::UpdateTextureBindingsImpl(uint32_t fetch_constant_mask) {
  // These image views are about to change - let the command processor know the
  // texture descriptor sets referencing them need to be rewritten.
  texture_bindings_changed_ |= fetch_constant_mask;
  uint32_t bindings_remaining = fetch_constant_mask;
  uint32_t binding_index;
  while (rex::bit_scan_forward(bindings_remaining, &binding_index)) {
    bindings_remaining &= ~(UINT32_C(1) << binding_index);
    VulkanTextureBinding& vulkan_binding = vulkan_texture_bindings_[binding_index];
    vulkan_binding.Reset();
    const TextureBinding* binding = GetValidTextureBinding(binding_index);
    if (!binding) {
      continue;
    }
    const HostFormatPair& host_format_pair = GetHostFormatPair(binding->key);
    bool uses_unsigned = texture_util::IsAnySignNotSigned(binding->swizzled_signs);
    bool uses_signed = texture_util::IsAnySignSigned(binding->swizzled_signs);
    xenos::TextureFormat format = binding->key.format;
    if (uses_unsigned && host_format_pair.format_unsigned.format == VK_FORMAT_UNDEFINED) {
      unsupported_format_features_used_[uint32_t(format)] |= kUnsupportedUnormBit;
    }
    if (uses_signed && host_format_pair.format_signed.format == VK_FORMAT_UNDEFINED) {
      unsupported_format_features_used_[uint32_t(format)] |= kUnsupportedSnormBit;
    }
    if (IsSignedVersionSeparateForFormat(binding->key)) {
      if (binding->texture && uses_unsigned &&
          host_format_pair.format_unsigned.format != VK_FORMAT_UNDEFINED) {
        auto* texture = static_cast<VulkanTexture*>(binding->texture);
        vulkan_binding.image_view_unsigned =
            texture->GetView(false, texture->ViewSwizzle(binding->host_swizzle));
      }
      if (binding->texture_signed && uses_signed &&
          host_format_pair.format_signed.format != VK_FORMAT_UNDEFINED) {
        auto* texture_signed = static_cast<VulkanTexture*>(binding->texture_signed);
        vulkan_binding.image_view_signed =
            texture_signed->GetView(true, texture_signed->ViewSwizzle(binding->host_swizzle));
      }
    } else {
      VulkanTexture* texture = static_cast<VulkanTexture*>(binding->texture);
      if (texture) {
        if (uses_unsigned && host_format_pair.format_unsigned.format != VK_FORMAT_UNDEFINED) {
          vulkan_binding.image_view_unsigned =
              texture->GetView(false, texture->ViewSwizzle(binding->host_swizzle));
        }
        if (uses_signed && host_format_pair.format_signed.format != VK_FORMAT_UNDEFINED) {
          vulkan_binding.image_view_signed =
              texture->GetView(true, texture->ViewSwizzle(binding->host_swizzle));
        }
      }
    }
  }
}

void VulkanTextureCache::RebindTexture(const Texture& texture) {
  uint32_t bindings_using = 0;
  for (uint32_t i = 0; i < 32; ++i) {
    const TextureBinding* binding = GetValidTextureBinding(i);
    if (binding && (binding->texture == &texture || binding->texture_signed == &texture)) {
      bindings_using |= UINT32_C(1) << i;
    }
  }
  if (bindings_using) {
    UpdateTextureBindingsImpl(bindings_using);
  }
}

bool VulkanTextureCache::CopyResolveIntoTexture(
    uint32_t dest_base, uint32_t dest_pitch_texels, uint32_t width, uint32_t height,
    xenos::TextureFormat format, xenos::Endian endianness, bool red_blue_swap, VkImage source_image,
    VkPipelineStageFlags source_stage_mask, VkAccessFlags source_access_mask,
    VkImageLayout source_layout, uint32_t source_x, uint32_t source_y) {
  if (IsDrawResolutionScaled() || !width || !height || (dest_base & 0xFFF) || !dest_pitch_texels ||
      (dest_pitch_texels & 31) || width > dest_pitch_texels) {
    return false;
  }
  // The key a fetch constant gives for the surface (BindingInfoFromFetchConstant
  // with one level: no mip page); packed mips may be either.
  TextureKey key;
  key.base_page = (dest_base & 0x1FFFFFFF) >> 12;
  key.dimension = xenos::DataDimension::k2DOrStacked;
  key.tiled = 1;
  key.pitch = dest_pitch_texels >> 5;
  key.format = format;
  key.endianness = endianness;
  key.is_valid = 1;
  auto find_at_size = [&](uint32_t texture_width, uint32_t texture_height) -> Texture* {
    key.width_minus_1 = texture_width - 1;
    key.height_minus_1 = texture_height - 1;
    for (uint32_t packed_mips = 0; packed_mips <= 1; ++packed_mips) {
      key.packed_mips = packed_mips;
      if (Texture* texture = FindExistingTexture(key)) {
        return texture;
      }
    }
    return nullptr;
  };
  Texture* found = find_at_size(width, height);
  if (!found) {
    // The surface's own size, which the resolve rounded up to whole 8x8
    // blocks, can be up to 7 texels smaller each way: the size found last time
    // first, else each of them (not again while no texture has been created
    // since none was found).
    constexpr uint32_t kBlock = xenos::kResolveAlignmentPixels;
    // Every field whole: 17-bit page, 11-bit block counts, 9-bit pitch, 6-bit
    // format, 2-bit endianness, and a bit for "used".
    const uint64_t resolve_id = (uint64_t(1) << 63) | (uint64_t(key.base_page) << 39) |
                                (uint64_t(width / kBlock) << 28) |
                                (uint64_t(height / kBlock) << 17) | (uint64_t(key.pitch) << 8) |
                                (uint64_t(format) << 2) | uint64_t(endianness);
    ResolvedSurfaceSize& last =
        resolved_surface_sizes_[(resolve_id * UINT64_C(0x9E3779B97F4A7C15)) >> 58];
    const bool same_resolve = last.resolve == resolve_id;
    if (same_resolve && last.width) {
      found = find_at_size(last.width, last.height);
    }
    if (!found && !(same_resolve && !last.width && last.textures_created == textures_created())) {
      for (uint32_t narrower = 0; narrower < kBlock && narrower < width && !found; ++narrower) {
        for (uint32_t shorter = narrower ? 0 : 1; shorter < kBlock && shorter < height && !found;
             ++shorter) {
          found = find_at_size(width - narrower, height - shorter);
        }
      }
      last.resolve = resolve_id;
      last.width = found ? key.GetWidth() : 0;
      last.height = found ? key.GetHeight() : 0;
      last.textures_created = textures_created();
    }
  }
  if (!found) {
    // Usually the surface isn't sampled (yet).
    return false;
  }
  // Why not, once for each reason.
  static uint32_t reasons_logged = 0;
  auto log_skip_once = [](uint32_t reason, const std::string& why) {
    if (!(reasons_logged & (UINT32_C(1) << reason))) {
      reasons_logged |= UINT32_C(1) << reason;
      REXGPU_INFO("vulkan_resolve_into_textures: a resolve not copied into its texture: {}", why);
    }
  };
  if (found->is_replacement() || found->GetGuestMipsSize() || !found->GetGuestBaseSize()) {
    log_skip_once(0, fmt::format("the texture at 0x{:08X}: replacement {}, mips {} bytes",
                                 dest_base, uint32_t(found->is_replacement()),
                                 found->GetGuestMipsSize()));
    return false;
  }
  // Only a format loaded as a plain copy of its texels holds what the render
  // target does, bit for bit.
  const TextureKey found_key = found->key();
  const HostFormatPair& host_format_pair = GetHostFormatPair(found_key);
  if (host_format_pair.format_unsigned.load_shader != kLoadShaderIndex32bpb ||
      host_format_pair.format_unsigned.format != VK_FORMAT_R8G8B8A8_UNORM) {
    log_skip_once(1, fmt::format("format {} is converted when loaded", uint32_t(format)));
    return false;
  }
  // Red and blue are swapped back by the views, which some devices can't do
  // (portability subset).
  if (red_blue_swap && !command_processor_.GetVulkanDevice()->properties().imageViewFormatSwizzle) {
    log_skip_once(2, "red and blue swapped, and this device's image views can't swap them back");
    return false;
  }
  VulkanTexture& texture = *static_cast<VulkanTexture*>(found);
  const uint32_t texture_width = found_key.GetWidth();
  const uint32_t texture_height = found_key.GetHeight();

  // The render target: from its last use to the copy's source.
  command_processor_.PushImageMemoryBarrier(
      source_image, ui::vulkan::util::InitializeSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT),
      source_stage_mask, VK_PIPELINE_STAGE_TRANSFER_BIT, source_access_mask,
      VK_ACCESS_TRANSFER_READ_BIT, source_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
  // The texture: from its last use (sampling, or a copy into it, which must
  // finish before this one writes) to the copy's destination.
  texture.MarkAsUsed();
  VulkanTexture::Usage old_usage = texture.SetUsage(VulkanTexture::Usage::kTransferDestination);
  VkPipelineStageFlags texture_src_stage_mask, texture_dst_stage_mask;
  VkAccessFlags texture_src_access_mask, texture_dst_access_mask;
  VkImageLayout texture_old_layout, texture_new_layout;
  GetTextureUsageMasks(old_usage, texture_src_stage_mask, texture_src_access_mask,
                       texture_old_layout);
  GetTextureUsageMasks(VulkanTexture::Usage::kTransferDestination, texture_dst_stage_mask,
                       texture_dst_access_mask, texture_new_layout);
  if (!texture_src_stage_mask) {
    texture_src_stage_mask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
  }
  command_processor_.PushImageMemoryBarrier(
      texture.image(), ui::vulkan::util::InitializeSubresourceRange(), texture_src_stage_mask,
      texture_dst_stage_mask, texture_src_access_mask, texture_dst_access_mask, texture_old_layout,
      texture_new_layout, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, false);
  // Copies can't be done in a render pass.
  command_processor_.SubmitBarriers(true);

  VkImageCopy& region = *command_processor_.deferred_command_buffer().CmdCopyImageEmplace(
      source_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, texture.image(),
      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1);
  region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  region.srcSubresource.mipLevel = 0;
  region.srcSubresource.baseArrayLayer = 0;
  region.srcSubresource.layerCount = 1;
  region.srcOffset.x = int32_t(source_x);
  region.srcOffset.y = int32_t(source_y);
  region.srcOffset.z = 0;
  region.dstSubresource = region.srcSubresource;
  region.dstOffset.x = 0;
  region.dstOffset.y = 0;
  region.dstOffset.z = 0;
  region.extent.width = texture_width;
  region.extent.height = texture_height;
  region.extent.depth = 1;

  // The resolve has written the same texels to the guest memory (with red and
  // blue swapped if it swapped them), which outdated the texture; it now holds
  // them. Bindings with views made for the other order are looked up again.
  if (texture.red_blue_swapped() != red_blue_swap) {
    texture.set_red_blue_swapped(red_blue_swap);
    RebindTexture(texture);
  }
  MarkTextureUpToDate(texture);
  static bool logged = false;
  if (!logged) {
    logged = true;
    REXGPU_INFO(
        "VulkanTextureCache: resolved surfaces copied straight into their textures "
        "(vulkan_resolve_into_textures), the first {}x{} at 0x{:08X}",
        texture_width, texture_height, dest_base);
  }
  return true;
}

VulkanTextureCache::VulkanTexture::VulkanTexture(VulkanTextureCache& texture_cache,
                                                 const TextureKey& key, VkImage image,
                                                 VmaAllocation allocation, bool track_usage)
    : Texture(texture_cache, key, track_usage), image_(image), allocation_(allocation) {
  VmaAllocationInfo allocation_info;
  vmaGetAllocationInfo(texture_cache.vma_allocator_, allocation_, &allocation_info);
  SetHostMemoryUsage(uint64_t(allocation_info.size));
  device_memory::Get().Allocated(device_memory::Use::kTexture, allocation_info.memoryType,
                                 allocation_info.size);
}

VulkanTextureCache::VulkanTexture::~VulkanTexture() {
  const VulkanTextureCache& vulkan_texture_cache =
      static_cast<const VulkanTextureCache&>(texture_cache());
  const ui::vulkan::VulkanDevice* const vulkan_device =
      vulkan_texture_cache.command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  for (const auto& view_pair : views_) {
    dfn.vkDestroyImageView(device, view_pair.second, nullptr);
  }
  if (image_view_3d_as_2d_unsigned_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, image_view_3d_as_2d_unsigned_, nullptr);
  }
  if (image_view_3d_as_2d_signed_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, image_view_3d_as_2d_signed_, nullptr);
  }
  if (direct_load_descriptor_set_ != VK_NULL_HANDLE) {
    dfn.vkFreeDescriptorSets(device, direct_load_descriptor_pool_, 1, &direct_load_descriptor_set_);
  }
  if (direct_load_view_ != VK_NULL_HANDLE) {
    dfn.vkDestroyImageView(device, direct_load_view_, nullptr);
  }
  VmaAllocationInfo allocation_info;
  vmaGetAllocationInfo(vulkan_texture_cache.vma_allocator_, allocation_, &allocation_info);
  device_memory::Get().Freed(device_memory::Use::kTexture, allocation_info.memoryType,
                             allocation_info.size);
  vmaDestroyImage(vulkan_texture_cache.vma_allocator_, image_, allocation_);
}

VkImageView VulkanTextureCache::VulkanTexture::GetView(bool is_signed, uint32_t host_swizzle,
                                                       bool is_array) {
  xenos::DataDimension dimension = key().dimension;
  if (dimension == xenos::DataDimension::k3D || dimension == xenos::DataDimension::kCube) {
    is_array = false;
  }

  const VulkanTextureCache& vulkan_texture_cache =
      static_cast<const VulkanTextureCache&>(texture_cache());

  ViewKey view_key;

  const HostFormatPair& host_format_pair = vulkan_texture_cache.GetHostFormatPair(key());
  VkFormat format =
      (is_signed ? host_format_pair.format_signed : host_format_pair.format_unsigned).format;
  if (format == VK_FORMAT_UNDEFINED) {
    return VK_NULL_HANDLE;
  }
  // If not distinguishing between unsigned and signed formats for the same
  // image, don't create two views. As this happens within an image, no need to
  // care about whether unsigned and signed images are separate - if they are
  // (or if there are only unsigned or only signed images), this image will have
  // either all views unsigned or all views signed.
  view_key.is_signed_separate_view = is_signed && (host_format_pair.format_signed.format !=
                                                   host_format_pair.format_unsigned.format);

  const ui::vulkan::VulkanDevice* const vulkan_device =
      vulkan_texture_cache.command_processor_.GetVulkanDevice();

  if (!vulkan_device->properties().imageViewFormatSwizzle) {
    host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA;
  }
  view_key.host_swizzle = host_swizzle;

  view_key.is_array = uint32_t(is_array);

  // Try to find an existing view.
  auto it = views_.find(view_key);
  if (it != views_.end()) {
    return it->second;
  }

  // Create a new view.
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  VkImageViewCreateInfo view_create_info;
  view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_create_info.pNext = nullptr;
  view_create_info.flags = 0;
  view_create_info.image = image();
  view_create_info.format = format;
  view_create_info.components.r = GetComponentSwizzle(host_swizzle, 0);
  view_create_info.components.g = GetComponentSwizzle(host_swizzle, 1);
  view_create_info.components.b = GetComponentSwizzle(host_swizzle, 2);
  view_create_info.components.a = GetComponentSwizzle(host_swizzle, 3);
  view_create_info.subresourceRange = ui::vulkan::util::InitializeSubresourceRange();
  switch (dimension) {
    case xenos::DataDimension::k3D:
      view_create_info.viewType = VK_IMAGE_VIEW_TYPE_3D;
      break;
    case xenos::DataDimension::kCube:
      view_create_info.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
      break;
    default:
      if (is_array) {
        view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      } else {
        view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_create_info.subresourceRange.layerCount = 1;
      }
      break;
  }
  // An image with the extended usage (vulkan_texture_load_direct) passes all
  // its usages to its views, and the storage one may not be supported by this
  // format: the view is only sampled.
  VkImageViewUsageCreateInfo view_usage_create_info;
  if (direct_load_) {
    view_usage_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
    view_usage_create_info.pNext = nullptr;
    view_usage_create_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    view_create_info.pNext = &view_usage_create_info;
  }
  VkImageView view;
  if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &view) != VK_SUCCESS) {
    REXGPU_ERROR(
        "VulkanTextureCache: Failed to create an image view for Vulkan format "
        "{} ({}signed) with swizzle 0x{:3X}",
        uint32_t(format), is_signed ? "" : "un", host_swizzle);
    return VK_NULL_HANDLE;
  }
  views_.emplace(view_key, view);
  return view;
}

VkImageView VulkanTextureCache::VulkanTexture::GetOrCreate3DAs2DImageView(bool is_signed,
                                                                          uint32_t host_swizzle) {
  if (!REXCVAR_GET(gpu_3d_to_2d_texture)) {
    return VK_NULL_HANDLE;
  }

  VkImageView& cached_view =
      is_signed ? image_view_3d_as_2d_signed_ : image_view_3d_as_2d_unsigned_;
  if (cached_view != VK_NULL_HANDLE) {
    return cached_view;
  }

  VulkanTextureCache& vulkan_texture_cache = static_cast<VulkanTextureCache&>(texture_cache());

  if (!texture_3d_as_2d_) {
    const HostFormatPair& host_format_pair = vulkan_texture_cache.GetHostFormatPair(key());
    VkFormat wrapper_format = host_format_pair.format_unsigned.format;
    if (wrapper_format == VK_FORMAT_UNDEFINED) {
      wrapper_format = host_format_pair.format_signed.format;
    }
    if (wrapper_format == VK_FORMAT_UNDEFINED) {
      return VK_NULL_HANDLE;
    }

    VkImageCreateInfo image_create_info = {};
    image_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image_create_info.pNext = nullptr;
    image_create_info.flags = 0;
    image_create_info.imageType = VK_IMAGE_TYPE_2D;
    image_create_info.format = wrapper_format;
    image_create_info.extent.width = key().GetWidth();
    image_create_info.extent.height = key().GetHeight();
    if (key().scaled_resolve) {
      image_create_info.extent.width *= vulkan_texture_cache.draw_resolution_scale_x();
      image_create_info.extent.height *= vulkan_texture_cache.draw_resolution_scale_y();
    }
    image_create_info.extent.depth = 1;
    image_create_info.mipLevels = 1;
    image_create_info.arrayLayers = 1;
    image_create_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_create_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    image_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_create_info.queueFamilyIndexCount = 0;
    image_create_info.pQueueFamilyIndices = nullptr;
    image_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage image_2d;
    VmaAllocation allocation_2d;
    if (VkResult result = CreateTextureImage(vulkan_texture_cache.vma_allocator_,
                                             image_create_info, image_2d, allocation_2d)) {
      device_memory::ReportImageFailure(vulkan_texture_cache.command_processor_.GetVulkanDevice(),
                                        device_memory::Use::kTexture, image_create_info, result);
      REXGPU_ERROR("VulkanTextureCache: Failed to create 3D-as-2D wrapper image");
      return VK_NULL_HANDLE;
    }

    TextureKey key_2d = key();
    key_2d.depth_or_array_size_minus_1 = 0;
    key_2d.mip_max_level = 0;
    texture_3d_as_2d_.reset(
        new VulkanTexture(vulkan_texture_cache, key_2d, image_2d, allocation_2d, false));
    texture_3d_as_2d_->SetForceLoad3DTiling(true);

    if (!vulkan_texture_cache.LoadTextureData(*texture_3d_as_2d_)) {
      REXGPU_ERROR("VulkanTextureCache: Failed to load 3D-as-2D wrapper data");
      texture_3d_as_2d_.reset();
      return VK_NULL_HANDLE;
    }

    if (!vulkan_texture_cache.command_processor_.PushImageMemoryBarrier(
            texture_3d_as_2d_->image(), ui::vulkan::util::InitializeSubresourceRange(),
            VK_PIPELINE_STAGE_TRANSFER_BIT, vulkan_texture_cache.guest_shader_pipeline_stages_,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)) {
      texture_3d_as_2d_.reset();
      return VK_NULL_HANDLE;
    }
    texture_3d_as_2d_->SetUsage(Usage::kGuestShaderSampled);
  }

  const HostFormatPair& host_format_pair = vulkan_texture_cache.GetHostFormatPair(key());
  VkFormat view_format =
      (is_signed ? host_format_pair.format_signed : host_format_pair.format_unsigned).format;
  if (view_format == VK_FORMAT_UNDEFINED) {
    return VK_NULL_HANDLE;
  }

  const ui::vulkan::VulkanDevice* const vulkan_device =
      vulkan_texture_cache.command_processor_.GetVulkanDevice();
  if (!vulkan_device->properties().imageViewFormatSwizzle) {
    host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA;
  }

  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  VkImageViewCreateInfo view_create_info = {};
  view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_create_info.pNext = nullptr;
  view_create_info.flags = 0;
  view_create_info.image = texture_3d_as_2d_->image();
  view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
  view_create_info.format = view_format;
  view_create_info.components.r = GetComponentSwizzle(host_swizzle, 0);
  view_create_info.components.g = GetComponentSwizzle(host_swizzle, 1);
  view_create_info.components.b = GetComponentSwizzle(host_swizzle, 2);
  view_create_info.components.a = GetComponentSwizzle(host_swizzle, 3);
  view_create_info.subresourceRange = ui::vulkan::util::InitializeSubresourceRange();
  view_create_info.subresourceRange.layerCount = 1;

  if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &cached_view) != VK_SUCCESS) {
    REXGPU_ERROR("VulkanTextureCache: Failed to create 3D-as-2D wrapper image view");
    return VK_NULL_HANDLE;
  }

  return cached_view;
}

VulkanTextureCache::VulkanTextureCache(const RegisterFile& register_file,
                                       VulkanSharedMemory& shared_memory,
                                       uint32_t draw_resolution_scale_x,
                                       uint32_t draw_resolution_scale_y,
                                       VulkanCommandProcessor& command_processor,
                                       VkPipelineStageFlags guest_shader_pipeline_stages)
    : TextureCache(register_file, shared_memory, draw_resolution_scale_x, draw_resolution_scale_y),
      command_processor_(command_processor),
      guest_shader_pipeline_stages_(guest_shader_pipeline_stages) {}

bool VulkanTextureCache::EnsureScaledResolveMemoryCommitted(uint32_t start_unscaled,
                                                            uint32_t length_unscaled,
                                                            uint32_t length_scaled_alignment_log2) {
  if (!IsDrawResolutionScaled()) {
    return true;
  }

  // Dispatch to sparse implementation if supported
  if (sparse_scaled_resolve_supported_) {
    return EnsureScaledResolveMemoryCommittedSparse(start_unscaled, length_unscaled,
                                                    length_scaled_alignment_log2);
  }

  // Simple non-overlapping buffer implementation (fallback)
  if (length_unscaled == 0) {
    return true;
  }

  if (start_unscaled > SharedMemory::kBufferSize ||
      (SharedMemory::kBufferSize - start_unscaled) < length_unscaled) {
    return false;
  }

  uint32_t draw_resolution_scale_area = draw_resolution_scale_x() * draw_resolution_scale_y();
  uint64_t start_scaled = uint64_t(start_unscaled) * draw_resolution_scale_area;
  uint64_t length_scaled_alignment_bits = (UINT64_C(1) << length_scaled_alignment_log2) - 1;
  uint64_t length_scaled =
      (uint64_t(length_unscaled) * draw_resolution_scale_area + length_scaled_alignment_bits) &
      ~length_scaled_alignment_bits;

  // Check if any existing buffer covers this range

  bool range_covered = false;
  for (const ScaledResolveBuffer& buffer : scaled_resolve_buffers_) {
    if (buffer.range_start_scaled <= start_scaled &&
        (buffer.range_start_scaled + buffer.range_length_scaled) >=
            (start_scaled + length_scaled)) {
      // This buffer covers the requested range
      scaled_resolve_current_range_start_scaled_ = buffer.range_start_scaled;
      scaled_resolve_current_range_length_scaled_ = buffer.range_length_scaled;
      range_covered = true;
      break;
    }
  }

  if (!range_covered) {
    // Need to create a new buffer or extend an existing one
    // For simplicity and to avoid fragmentation, we'll use a fixed-size buffer
    // approach similar to D3D12 (but smaller - 256MB chunks instead of 2GB)
    constexpr uint64_t kBufferSize = 256 * 1024 * 1024;  // 256MB per buffer

    // Round up the range to cover complete buffer chunks
    uint64_t buffer_start = (start_scaled / kBufferSize) * kBufferSize;
    uint64_t buffer_end =
        ((start_scaled + length_scaled + kBufferSize - 1) / kBufferSize) * kBufferSize;
    uint64_t buffer_size = buffer_end - buffer_start;

    // Check again if this expanded range is covered
    bool expanded_range_covered = false;
    for (const ScaledResolveBuffer& buffer : scaled_resolve_buffers_) {
      if (buffer.range_start_scaled <= buffer_start &&
          (buffer.range_start_scaled + buffer.range_length_scaled) >= buffer_end) {
        scaled_resolve_current_range_start_scaled_ = buffer.range_start_scaled;
        scaled_resolve_current_range_length_scaled_ = buffer.range_length_scaled;
        expanded_range_covered = true;
        break;
      }
    }

    if (!expanded_range_covered) {
      // Limit the number of buffers to prevent unbounded growth
      constexpr size_t kMaxBuffers = 32;  // Maximum 8GB total (32 * 256MB)
      if (scaled_resolve_buffers_.size() >= kMaxBuffers) {
        // Reuse the least recently used buffer
        // For now, just reuse the first buffer (simple LRU would be better)
        ScaledResolveBuffer& reused_buffer = scaled_resolve_buffers_[0];
        reused_buffer.range_start_scaled = buffer_start;
        reused_buffer.range_length_scaled = buffer_size;
        scaled_resolve_current_range_start_scaled_ = buffer_start;
        scaled_resolve_current_range_length_scaled_ = buffer_size;
      } else {
        ScaledResolveBuffer new_buffer;
        new_buffer.size = buffer_size;

        VkBufferCreateInfo buffer_create_info = {};
        buffer_create_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buffer_create_info.size = new_buffer.size;
        buffer_create_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        buffer_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        VmaAllocationCreateInfo allocation_create_info = {};
        allocation_create_info.usage = VMA_MEMORY_USAGE_GPU_ONLY;

        VkResult result =
            vmaCreateBuffer(vma_allocator_, &buffer_create_info, &allocation_create_info,
                            &new_buffer.buffer, &new_buffer.allocation, nullptr);

        if (result != VK_SUCCESS) {
          REXGPU_ERROR("VulkanTextureCache: Failed to create scaled resolve buffer: {}",
                       static_cast<int>(result));
          return false;
        }

        new_buffer.range_start_scaled = buffer_start;
        new_buffer.range_length_scaled = buffer_size;

        scaled_resolve_buffers_.push_back(new_buffer);
        scaled_resolve_current_range_start_scaled_ = buffer_start;
        scaled_resolve_current_range_length_scaled_ = buffer_size;
      }
    }
  }

  return true;
}

bool VulkanTextureCache::MakeScaledResolveRangeCurrent(uint32_t start_unscaled,
                                                       uint32_t length_unscaled,
                                                       uint32_t length_scaled_alignment_log2) {
  if (!IsDrawResolutionScaled()) {
    return false;
  }

  // Dispatch to sparse implementation if supported
  if (sparse_scaled_resolve_supported_) {
    return MakeScaledResolveRangeCurrentSparse(start_unscaled, length_unscaled,
                                               length_scaled_alignment_log2);
  }

  // Simple non-overlapping buffer implementation (fallback)
  // First ensure the memory is committed (creates buffers if needed)
  if (!EnsureScaledResolveMemoryCommitted(start_unscaled, length_unscaled,
                                          length_scaled_alignment_log2)) {
    return false;
  }

  const uint32_t draw_resolution_scale_area = draw_resolution_scale_x() * draw_resolution_scale_y();
  const uint64_t start_scaled = uint64_t(start_unscaled) * draw_resolution_scale_area;

  const uint64_t length_scaled_alignment_bits = (UINT64_C(1) << length_scaled_alignment_log2) - 1;
  const uint64_t length_scaled =
      (uint64_t(length_unscaled) * draw_resolution_scale_area + length_scaled_alignment_bits) &
      ~length_scaled_alignment_bits;
  const uint64_t end_scaled = start_scaled + length_scaled;

  // Find which buffer contains this entire range (not just the start)
  for (size_t i = 0; i < scaled_resolve_buffers_.size(); ++i) {
    const ScaledResolveBuffer& buffer = scaled_resolve_buffers_[i];
    if (start_scaled >= buffer.range_start_scaled &&
        end_scaled <= (buffer.range_start_scaled + buffer.range_length_scaled)) {
      scaled_resolve_current_buffer_index_ = i;
      return true;
    }
  }

  return false;
}

VkBuffer VulkanTextureCache::GetCurrentScaledResolveBuffer() const {
  if (sparse_scaled_resolve_supported_) {
    if (scaled_resolve_current_buffer_index_ < kMaxScaledResolveSparseBuffers &&
        scaled_resolve_sparse_buffers_[scaled_resolve_current_buffer_index_]) {
      return scaled_resolve_sparse_buffers_[scaled_resolve_current_buffer_index_]->buffer();
    }
    return VK_NULL_HANDLE;
  }
  if (scaled_resolve_current_buffer_index_ >= scaled_resolve_buffers_.size()) {
    return VK_NULL_HANDLE;
  }
  return scaled_resolve_buffers_[scaled_resolve_current_buffer_index_].buffer;
}

// Sparse scaled resolve helper functions

size_t VulkanTextureCache::GetScaledResolveSparseBufferCount() const {
  // Each buffer is 2GB, and buffer N covers [N GB .. (N+2) GB)
  // So for an address space of X bytes, we need ceil((X-1) / 1GB) buffers
  // (or 0 if X <= 2GB, but we handle that with max)
  uint64_t address_space =
      uint64_t(SharedMemory::kBufferSize) * draw_resolution_scale_x() * draw_resolution_scale_y();
  // Number of buffers needed: ceil((address_space - 1) / 1GB)
  // For 3x3 (4.5GB): (4.5GB - 1) / 1GB = 3.5 -> 4 buffers
  // For 2x2 (2GB): (2GB - 1) / 1GB = 0.99 -> 1 buffer
  // For 1x1 (512MB): (512MB - 1) / 1GB = 0 -> but we need at least 1
  if (address_space <= kScaledResolveSparseBufferSize) {
    return 1;
  }
  return size_t((address_space - 1) >> 30);
}

std::array<size_t, 2> VulkanTextureCache::GetPossibleScaledResolveBufferIndices(
    uint64_t address_scaled) const {
  // Given an address, find which buffers could contain it.
  // Buffer N covers [N GB .. (N+2) GB), so address A could be in:
  // - Buffer floor(A/1GB) if it exists (address is in [N GB .. (N+1) GB) part)
  // - Buffer floor(A/1GB) - 1 if it exists (address is in [(N-1)+1 GB .. N+1
  // GB) part)
  size_t gb_index = size_t(address_scaled >> 30);
  size_t buffer_count = GetScaledResolveSparseBufferCount();
  size_t max_buffer_index = buffer_count > 0 ? buffer_count - 1 : 0;

  // First possible buffer: the one starting at this GB
  size_t buffer_a = std::min(gb_index, max_buffer_index);
  // Second possible buffer: the one starting 1GB earlier (if it exists)
  size_t buffer_b =
      gb_index > 0 ? std::min(gb_index - 1, max_buffer_index) : max_buffer_index + 1;  // Invalid

  return {buffer_a, buffer_b};
}

bool VulkanTextureCache::InitializeSparseScaledResolve() {
  if (!IsDrawResolutionScaled()) {
    return true;
  }

  if (!REXCVAR_GET(tiled_shared_memory)) {
    REXGPU_INFO("VulkanTextureCache: Sparse scaled resolve disabled by CVAR");
    return true;
  }

  const ui::vulkan::VulkanDevice* vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Properties& device_properties = vulkan_device->properties();

  if (!device_properties.sparseBinding || !device_properties.sparseResidencyBuffer) {
    REXGPU_INFO(
        "VulkanTextureCache: Sparse binding not supported, using simple "
        "buffers");
    return true;
  }

  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  VkDevice device = vulkan_device->device();

  size_t buffer_count = GetScaledResolveSparseBufferCount();
  REXGPU_INFO(
      "VulkanTextureCache: Creating {} sparse scaled resolve buffers (2GB "
      "each)",
      buffer_count);

  // Create the sparse buffers
  for (size_t i = 0; i < buffer_count; ++i) {
    VkBufferCreateInfo buffer_create_info = {};
    buffer_create_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buffer_create_info.flags =
        VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;
    buffer_create_info.size = kScaledResolveSparseBufferSize;
    buffer_create_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    buffer_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VkBuffer buffer;
    VkResult result = dfn.vkCreateBuffer(device, &buffer_create_info, nullptr, &buffer);
    if (result != VK_SUCCESS) {
      REXGPU_ERROR("VulkanTextureCache: Failed to create sparse buffer {}: error {}", i,
                   static_cast<int>(result));
      ShutdownSparseScaledResolve();
      return true;  // Fall back to simple buffers
    }

    scaled_resolve_sparse_buffers_[i] = std::make_unique<ScaledResolveSparseBuffer>(buffer);
  }

  // Get memory requirements for the sparse buffers
  VkMemoryRequirements memory_requirements;
  dfn.vkGetBufferMemoryRequirements(device, scaled_resolve_sparse_buffers_[0]->buffer(),
                                    &memory_requirements);

  // Find a suitable device-local memory type
  if (!rex::bit_scan_forward(
          memory_requirements.memoryTypeBits & vulkan_device->memory_types().device_local,
          &scaled_resolve_memory_type_)) {
    REXGPU_ERROR(
        "VulkanTextureCache: Failed to find suitable memory type for sparse "
        "buffers");
    ShutdownSparseScaledResolve();
    return true;
  }

  // Calculate the number of heaps we might need
  uint64_t address_space =
      uint64_t(SharedMemory::kBufferSize) * draw_resolution_scale_x() * draw_resolution_scale_y();
  uint32_t max_heap_count =
      uint32_t((address_space + kScaledResolveHeapSize - 1) >> kScaledResolveHeapSizeLog2);
  scaled_resolve_heaps_.resize(max_heap_count, VK_NULL_HANDLE);
  scaled_resolve_heap_count_ = 0;

  sparse_scaled_resolve_supported_ = true;
  REXGPU_INFO(
      "VulkanTextureCache: Sparse scaled resolve initialized with {} buffers, "
      "max {} heaps",
      buffer_count, max_heap_count);

  return true;
}

void VulkanTextureCache::ShutdownSparseScaledResolve() {
  const ui::vulkan::VulkanDevice* vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  VkDevice device = vulkan_device->device();

  // Free all heaps
  for (VkDeviceMemory heap : scaled_resolve_heaps_) {
    if (heap != VK_NULL_HANDLE) {
      device_memory::Get().Forget(heap);
      dfn.vkFreeMemory(device, heap, nullptr);
    }
  }
  scaled_resolve_heaps_.clear();
  scaled_resolve_heap_count_ = 0;

  // Destroy sparse buffers
  for (auto& buffer : scaled_resolve_sparse_buffers_) {
    if (buffer) {
      dfn.vkDestroyBuffer(device, buffer->buffer(), nullptr);
      buffer.reset();
    }
  }

  scaled_resolve_memory_type_ = UINT32_MAX;
  sparse_scaled_resolve_supported_ = false;
}

void VulkanTextureCache::BindHeapToOverlappingBuffers(uint32_t heap_index, VkDeviceMemory heap) {
  // Calculate the address this heap covers
  uint64_t heap_address = uint64_t(heap_index) << kScaledResolveHeapSizeLog2;

  // Find which buffers this heap should be bound to
  auto [buffer_a, buffer_b] = GetPossibleScaledResolveBufferIndices(heap_address);

  size_t buffer_count = GetScaledResolveSparseBufferCount();

  // Bind to the first possible buffer
  if (buffer_a < buffer_count && scaled_resolve_sparse_buffers_[buffer_a]) {
    uint64_t offset_in_buffer = heap_address - (uint64_t(buffer_a) << 30);  // buffer_a * 1GB

    VkSparseMemoryBind bind = {};
    bind.resourceOffset = offset_in_buffer;
    bind.size = kScaledResolveHeapSize;
    bind.memory = heap;
    bind.memoryOffset = 0;
    bind.flags = 0;

    command_processor_.SparseBindBuffer(scaled_resolve_sparse_buffers_[buffer_a]->buffer(), 1,
                                        &bind, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  }

  // Bind to the second possible buffer (if different and valid)
  if (buffer_b < buffer_count && buffer_b != buffer_a && scaled_resolve_sparse_buffers_[buffer_b]) {
    uint64_t offset_in_buffer = heap_address - (uint64_t(buffer_b) << 30);  // buffer_b * 1GB

    VkSparseMemoryBind bind = {};
    bind.resourceOffset = offset_in_buffer;
    bind.size = kScaledResolveHeapSize;
    bind.memory = heap;
    bind.memoryOffset = 0;
    bind.flags = 0;

    command_processor_.SparseBindBuffer(scaled_resolve_sparse_buffers_[buffer_b]->buffer(), 1,
                                        &bind, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  }
}

bool VulkanTextureCache::EnsureScaledResolveMemoryCommittedSparse(
    uint32_t start_unscaled, uint32_t length_unscaled, uint32_t length_scaled_alignment_log2) {
  if (length_unscaled == 0) {
    return true;
  }

  if (start_unscaled > SharedMemory::kBufferSize ||
      (SharedMemory::kBufferSize - start_unscaled) < length_unscaled) {
    return false;
  }

  uint32_t draw_resolution_scale_area = draw_resolution_scale_x() * draw_resolution_scale_y();
  uint64_t start_scaled = uint64_t(start_unscaled) * draw_resolution_scale_area;
  uint64_t length_scaled_alignment_bits = (UINT64_C(1) << length_scaled_alignment_log2) - 1;
  uint64_t length_scaled =
      (uint64_t(length_unscaled) * draw_resolution_scale_area + length_scaled_alignment_bits) &
      ~length_scaled_alignment_bits;
  uint64_t end_scaled = start_scaled + length_scaled;

  // Calculate which heaps we need
  uint32_t heap_first = uint32_t(start_scaled >> kScaledResolveHeapSizeLog2);
  uint32_t heap_last = uint32_t((end_scaled - 1) >> kScaledResolveHeapSizeLog2);

  const ui::vulkan::VulkanDevice* vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  VkDevice device = vulkan_device->device();

  // Allocate and bind any heaps we need
  for (uint32_t heap_index = heap_first; heap_index <= heap_last; ++heap_index) {
    if (heap_index >= scaled_resolve_heaps_.size()) {
      REXGPU_ERROR("VulkanTextureCache: Heap index {} out of range (max {})", heap_index,
                   scaled_resolve_heaps_.size());
      return false;
    }

    if (scaled_resolve_heaps_[heap_index] == VK_NULL_HANDLE) {
      // Allocate a new heap. On integrated GPUs with a small carve-out, system
      // memory once device-local memory is half full (device_memory.h).
      VkMemoryRequirements buffer_memory_requirements;
      dfn.vkGetBufferMemoryRequirements(device, scaled_resolve_sparse_buffers_[0]->buffer(),
                                        &buffer_memory_requirements);
      VkDeviceMemory heap;
      uint32_t heap_memory_type;
      VkResult result = device_memory::AllocateSparseMemory(
          vulkan_device, device_memory::Use::kScaledResolve,
          buffer_memory_requirements.memoryTypeBits, scaled_resolve_memory_type_,
          kScaledResolveHeapSize, heap, heap_memory_type);
      if (result != VK_SUCCESS) {
        REXGPU_ERROR("VulkanTextureCache: Failed to allocate heap {}: error {}", heap_index,
                     static_cast<int>(result));
        // Free unused render targets at the frame end (vulkan_render_target_trim_percent).
        command_processor_.RequestRenderTargetTrim();
        return false;
      }

      scaled_resolve_heaps_[heap_index] = heap;
      ++scaled_resolve_heap_count_;

      // Bind this heap to all overlapping buffers
      BindHeapToOverlappingBuffers(heap_index, heap);
    }
  }

  return true;
}

bool VulkanTextureCache::MakeScaledResolveRangeCurrentSparse(
    uint32_t start_unscaled, uint32_t length_unscaled, uint32_t length_scaled_alignment_log2) {
  // First ensure the memory is committed
  if (!EnsureScaledResolveMemoryCommittedSparse(start_unscaled, length_unscaled,
                                                length_scaled_alignment_log2)) {
    return false;
  }

  uint32_t draw_resolution_scale_area = draw_resolution_scale_x() * draw_resolution_scale_y();
  uint64_t start_scaled = uint64_t(start_unscaled) * draw_resolution_scale_area;
  uint64_t length_scaled_alignment_bits = (UINT64_C(1) << length_scaled_alignment_log2) - 1;
  uint64_t length_scaled =
      (uint64_t(length_unscaled) * draw_resolution_scale_area + length_scaled_alignment_bits) &
      ~length_scaled_alignment_bits;
  uint64_t end_scaled = start_scaled + length_scaled;

  // Find a buffer that contains the entire range
  // Each buffer is 2GB and covers [buffer_index GB .. (buffer_index + 2) GB)
  auto [buffer_a, buffer_b] = GetPossibleScaledResolveBufferIndices(start_scaled);
  auto [end_buffer_a, end_buffer_b] =
      GetPossibleScaledResolveBufferIndices(end_scaled > 0 ? end_scaled - 1 : 0);

  // Check if buffer_a can contain both start and end
  size_t chosen_buffer = SIZE_MAX;
  if (buffer_a == end_buffer_a || buffer_a == end_buffer_b) {
    chosen_buffer = buffer_a;
  } else if (buffer_b == end_buffer_a || buffer_b == end_buffer_b) {
    chosen_buffer = buffer_b;
  }

  if (chosen_buffer == SIZE_MAX || chosen_buffer >= GetScaledResolveSparseBufferCount()) {
    REXGPU_ERROR("VulkanTextureCache: No buffer can contain range [{:X}, {:X})", start_scaled,
                 end_scaled);
    return false;
  }

  scaled_resolve_current_buffer_index_ = chosen_buffer;
  return true;
}

bool VulkanTextureCache::Initialize() {
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanInstance::Functions& ifn = vulkan_device->vulkan_instance()->functions();
  const VkPhysicalDevice physical_device = vulkan_device->physical_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  const ui::vulkan::VulkanDevice::Properties& device_properties = vulkan_device->properties();

  // Vulkan Memory Allocator.

  vma_allocator_ = ui::vulkan::CreateVmaAllocator(vulkan_device, true);
  if (vma_allocator_ == VK_NULL_HANDLE) {
    return false;
  }

  // Initialize sparse scaled resolve buffers if draw resolution scaling is
  // enabled and sparse binding is supported.
  if (!InitializeSparseScaledResolve()) {
    return false;
  }

  // Image formats.

  // Initialize to the best formats.
  for (size_t i = 0; i < rex::countof(host_formats_); ++i) {
    host_formats_[i] = kBestHostFormats[i];
  }

  // Check format support and switch to fallbacks if needed.
  constexpr VkFormatFeatureFlags kLinearFilterFeatures =
      VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
  VkFormatProperties r16_unorm_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16_UNORM,
                                          &r16_unorm_properties);
  VkFormatProperties r16_snorm_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16_SNORM,
                                          &r16_snorm_properties);
  VkFormatProperties r16g16_unorm_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16G16_UNORM,
                                          &r16g16_unorm_properties);
  VkFormatProperties r16g16_snorm_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16G16_SNORM,
                                          &r16g16_snorm_properties);
  VkFormatProperties r16g16b16a16_unorm_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16G16B16A16_UNORM,
                                          &r16g16b16a16_unorm_properties);
  VkFormatProperties r16g16b16a16_snorm_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16G16B16A16_SNORM,
                                          &r16g16b16a16_snorm_properties);
  VkFormatProperties r16g16b16a16_sfloat_properties;
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16G16B16A16_SFLOAT,
                                          &r16g16b16a16_sfloat_properties);
  VkFormatProperties format_properties;
  // k_Cr_Y1_Cb_Y0_REP, k_Y1_Cr_Y0_Cb_REP.
  HostFormatPair& host_format_gbgr =
      host_formats_[uint32_t(xenos::TextureFormat::k_Cr_Y1_Cb_Y0_REP)];
  assert_true(host_format_gbgr.format_unsigned.format == VK_FORMAT_G8B8G8R8_422_UNORM_KHR);
  assert_true(host_format_gbgr.format_signed.format == VK_FORMAT_UNDEFINED);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_G8B8G8R8_422_UNORM_KHR,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_gbgr.format_unsigned.load_shader = kLoadShaderIndexGBGR8ToRGB8;
    host_format_gbgr.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_gbgr.format_unsigned.block_compressed = false;
    host_format_gbgr.unsigned_signed_compatible = false;
  }
  HostFormatPair& host_format_bgrg =
      host_formats_[uint32_t(xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP)];
  assert_true(host_format_bgrg.format_unsigned.format == VK_FORMAT_B8G8R8G8_422_UNORM_KHR);
  assert_true(host_format_bgrg.format_signed.format == VK_FORMAT_UNDEFINED);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_B8G8R8G8_422_UNORM_KHR,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_bgrg.format_unsigned.load_shader = kLoadShaderIndexBGRG8ToRGB8;
    host_format_bgrg.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_bgrg.format_unsigned.block_compressed = false;
    host_format_bgrg.unsigned_signed_compatible = false;
  }
  // Expand R5G6B5 while loading if the native packed format can't be sampled.
  HostFormatPair& host_format_r5g6b5 = host_formats_[uint32_t(xenos::TextureFormat::k_5_6_5)];
  assert_true(host_format_r5g6b5.format_unsigned.format == VK_FORMAT_R5G6B5_UNORM_PACK16);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R5G6B5_UNORM_PACK16,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_r5g6b5.format_unsigned.load_shader = kLoadShaderIndexR5G6B5ToRGBA8;
    host_format_r5g6b5.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_r5g6b5.format_unsigned.block_compressed = false;
    host_format_r5g6b5.unsigned_signed_compatible = false;
  }
  // MoltenVK doesn't expose B4G4R4A4 sampling on all Metal devices. Expand
  // guest RGBA4444 texels to the universally supported RGBA8 format while
  // loading them instead of dropping the texture binding entirely.
  HostFormatPair& host_format_rgba4 = host_formats_[uint32_t(xenos::TextureFormat::k_4_4_4_4)];
  assert_true(host_format_rgba4.format_unsigned.format == VK_FORMAT_B4G4R4A4_UNORM_PACK16);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_B4G4R4A4_UNORM_PACK16,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_rgba4.format_unsigned.load_shader = kLoadShaderIndexRGBA4ToRGBA8;
    host_format_rgba4.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_rgba4.format_unsigned.block_compressed = false;
    host_format_rgba4.unsigned_signed_compatible = false;
  }
  // k_10_11_11, k_11_11_10 (+ _AS_16_16_16_16 variants) - if normalized
  // R16G16B16A16 is not linearly filterable, decode to normalized 16-bit in a
  // scratch buffer first, then convert it to float16 in-place in a second pass
  // before copying to the image.
  bool rgba16_norm_filterable =
      (r16g16b16a16_unorm_properties.optimalTilingFeatures & kLinearFilterFeatures) ==
          kLinearFilterFeatures &&
      (r16g16b16a16_snorm_properties.optimalTilingFeatures & kLinearFilterFeatures) ==
          kLinearFilterFeatures;
  bool rgba16_float_filterable = (r16g16b16a16_sfloat_properties.optimalTilingFeatures &
                                  kLinearFilterFeatures) == kLinearFilterFeatures;
  if (!rgba16_norm_filterable) {
    if (!rgba16_float_filterable) {
      REXGPU_ERROR(
          "VulkanTextureCache: Neither normalized nor float16 RGBA16 formats are linearly "
          "filterable for 10_11_11/11_11_10 texture fallback");
      return false;
    }
    REXGPU_WARN("VulkanTextureCache: Using RGBA16 float fallback for 10_11_11 / 11_11_10 textures");
    constexpr std::array<xenos::TextureFormat, 4> kR10G11B11Formats = {
        xenos::TextureFormat::k_10_11_11,
        xenos::TextureFormat::k_11_11_10,
        xenos::TextureFormat::k_10_11_11_AS_16_16_16_16,
        xenos::TextureFormat::k_11_11_10_AS_16_16_16_16,
    };
    for (xenos::TextureFormat format : kR10G11B11Formats) {
      HostFormatPair& host_format = host_formats_[uint32_t(format)];
      assert_true(host_format.format_unsigned.format == VK_FORMAT_R16G16B16A16_UNORM);
      assert_true(host_format.format_signed.format == VK_FORMAT_R16G16B16A16_SNORM);
      host_format.format_unsigned.format = VK_FORMAT_R16G16B16A16_SFLOAT;
      host_format.format_signed.format = VK_FORMAT_R16G16B16A16_SFLOAT;
      // Different source signednesses still need separate decoded data.
      host_format.unsigned_signed_compatible = false;
    }
  }
  // S3TC.
  // Not checking the textureCompressionBC feature because its availability
  // means that all BC formats are supported, however, the device may expose
  // some BC formats without this feature. Xenia doesn't use BC6H and BC7 at
  // all, and has fallbacks for each used format.
  // TODO(Triang3l): Raise the host texture memory usage limit if S3TC has to be
  // decompressed.
  // TODO(Triang3l): S3TC -> 5551 or 4444 as an option.
  // TODO(Triang3l): S3TC -> ETC2 / EAC (a huge research topic).
  HostFormatPair& host_format_dxt1 = host_formats_[uint32_t(xenos::TextureFormat::k_DXT1)];
  assert_true(host_format_dxt1.format_unsigned.format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_BC1_RGBA_UNORM_BLOCK,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_dxt1.format_unsigned.load_shader = kLoadShaderIndexDXT1ToRGBA8;
    host_format_dxt1.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_dxt1.format_unsigned.block_compressed = false;
    host_formats_[uint32_t(xenos::TextureFormat::k_DXT1_AS_16_16_16_16)] = host_format_dxt1;
  }
  HostFormatPair& host_format_dxt2_3 = host_formats_[uint32_t(xenos::TextureFormat::k_DXT2_3)];
  assert_true(host_format_dxt2_3.format_unsigned.format == VK_FORMAT_BC2_UNORM_BLOCK);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_BC2_UNORM_BLOCK,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_dxt2_3.format_unsigned.load_shader = kLoadShaderIndexDXT3ToRGBA8;
    host_format_dxt2_3.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_dxt2_3.format_unsigned.block_compressed = false;
    host_formats_[uint32_t(xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16)] = host_format_dxt2_3;
  }
  HostFormatPair& host_format_dxt4_5 = host_formats_[uint32_t(xenos::TextureFormat::k_DXT4_5)];
  assert_true(host_format_dxt4_5.format_unsigned.format == VK_FORMAT_BC3_UNORM_BLOCK);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_BC3_UNORM_BLOCK,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_dxt4_5.format_unsigned.load_shader = kLoadShaderIndexDXT5ToRGBA8;
    host_format_dxt4_5.format_unsigned.format = VK_FORMAT_R8G8B8A8_UNORM;
    host_format_dxt4_5.format_unsigned.block_compressed = false;
    host_formats_[uint32_t(xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16)] = host_format_dxt4_5;
  }
  HostFormatPair& host_format_dxn = host_formats_[uint32_t(xenos::TextureFormat::k_DXN)];
  assert_true(host_format_dxn.format_unsigned.format == VK_FORMAT_BC5_UNORM_BLOCK);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_BC5_UNORM_BLOCK,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_dxn.format_unsigned.load_shader = kLoadShaderIndexDXNToRG8;
    host_format_dxn.format_unsigned.format = VK_FORMAT_R8G8_UNORM;
    host_format_dxn.format_unsigned.block_compressed = false;
  }
  HostFormatPair& host_format_dxt5a = host_formats_[uint32_t(xenos::TextureFormat::k_DXT5A)];
  assert_true(host_format_dxt5a.format_unsigned.format == VK_FORMAT_BC4_UNORM_BLOCK);
  ifn.vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_BC4_UNORM_BLOCK,
                                          &format_properties);
  if ((format_properties.optimalTilingFeatures & kLinearFilterFeatures) != kLinearFilterFeatures) {
    host_format_dxt5a.format_unsigned.load_shader = kLoadShaderIndexDXT5AToR8;
    host_format_dxt5a.format_unsigned.format = VK_FORMAT_R8_UNORM;
    host_format_dxt5a.format_unsigned.block_compressed = false;
  }
  // Keep signed format support aligned with D3D12 for texture formats where
  // D3D12 doesn't expose signed sampling paths.
  constexpr std::array<xenos::TextureFormat, 19> kD3D12SignedUnsupportedFormats = {
      xenos::TextureFormat::k_1_5_5_5,
      xenos::TextureFormat::k_5_6_5,
      xenos::TextureFormat::k_6_5_5,
      xenos::TextureFormat::k_2_10_10_10,
      xenos::TextureFormat::k_Cr_Y1_Cb_Y0_REP,
      xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP,
      xenos::TextureFormat::k_4_4_4_4,
      xenos::TextureFormat::k_DXT1,
      xenos::TextureFormat::k_DXT2_3,
      xenos::TextureFormat::k_DXT4_5,
      xenos::TextureFormat::k_DXN,
      xenos::TextureFormat::k_DXT5A,
      xenos::TextureFormat::k_CTX1,
      xenos::TextureFormat::k_DXT1_AS_16_16_16_16,
      xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16,
      xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16,
      xenos::TextureFormat::k_2_10_10_10_AS_16_16_16_16,
      xenos::TextureFormat::k_DXT3A,
      xenos::TextureFormat::k_DXT3A_AS_1_1_1_1,
  };
  for (xenos::TextureFormat format : kD3D12SignedUnsupportedFormats) {
    HostFormatPair& host_format = host_formats_[uint32_t(format)];
    host_format.format_signed.load_shader = kLoadShaderIndexUnknown;
    host_format.format_signed.format = VK_FORMAT_UNDEFINED;
    host_format.format_signed.linear_filterable = false;
    host_format.unsigned_signed_compatible = false;
  }
  // k_16, k_16_16, k_16_16_16_16 - UNORM / SNORM are optional, fall back to
  // SFLOAT, which is mandatory and is always filterable.
  // For D3D12 parity, prefer keeping normalized-format sampling filterable over
  // keeping fixed-point precision if the host lacks linear filtering support on
  // UNORM/SNORM variants.
  VkFormatFeatureFlags norm16_required_features = kLinearFilterFeatures;
  HostFormatPair& host_format_16 = host_formats_[uint32_t(xenos::TextureFormat::k_16)];
  assert_true(host_format_16.format_unsigned.format == VK_FORMAT_R16_UNORM);
  if ((r16_unorm_properties.optimalTilingFeatures & norm16_required_features) !=
      norm16_required_features) {
    host_format_16.format_unsigned.load_shader = kLoadShaderIndexR16UNormToFloat;
    host_format_16.format_unsigned.format = VK_FORMAT_R16_SFLOAT;
  }
  assert_true(host_format_16.format_signed.format == VK_FORMAT_R16_SNORM);
  if ((r16_snorm_properties.optimalTilingFeatures & norm16_required_features) !=
      norm16_required_features) {
    host_format_16.format_signed.load_shader = kLoadShaderIndexR16SNormToFloat;
    host_format_16.format_signed.format = VK_FORMAT_R16_SFLOAT;
  }
  host_format_16.unsigned_signed_compatible =
      (host_format_16.format_unsigned.format == VK_FORMAT_R16_UNORM &&
       host_format_16.format_signed.format == VK_FORMAT_R16_SNORM) ||
      (host_format_16.format_unsigned.format == VK_FORMAT_R16_SFLOAT &&
       host_format_16.format_signed.format == VK_FORMAT_R16_SFLOAT);
  HostFormatPair& host_format_16_16 = host_formats_[uint32_t(xenos::TextureFormat::k_16_16)];
  assert_true(host_format_16_16.format_unsigned.format == VK_FORMAT_R16G16_UNORM);
  if ((r16g16_unorm_properties.optimalTilingFeatures & norm16_required_features) !=
      norm16_required_features) {
    host_format_16_16.format_unsigned.load_shader = kLoadShaderIndexRG16UNormToFloat;
    host_format_16_16.format_unsigned.format = VK_FORMAT_R16G16_SFLOAT;
  }
  assert_true(host_format_16_16.format_signed.format == VK_FORMAT_R16G16_SNORM);
  if ((r16g16_snorm_properties.optimalTilingFeatures & norm16_required_features) !=
      norm16_required_features) {
    host_format_16_16.format_signed.load_shader = kLoadShaderIndexRG16SNormToFloat;
    host_format_16_16.format_signed.format = VK_FORMAT_R16G16_SFLOAT;
  }
  host_format_16_16.unsigned_signed_compatible =
      (host_format_16_16.format_unsigned.format == VK_FORMAT_R16G16_UNORM &&
       host_format_16_16.format_signed.format == VK_FORMAT_R16G16_SNORM) ||
      (host_format_16_16.format_unsigned.format == VK_FORMAT_R16G16_SFLOAT &&
       host_format_16_16.format_signed.format == VK_FORMAT_R16G16_SFLOAT);
  HostFormatPair& host_format_16_16_16_16 =
      host_formats_[uint32_t(xenos::TextureFormat::k_16_16_16_16)];
  assert_true(host_format_16_16_16_16.format_unsigned.format == VK_FORMAT_R16G16B16A16_UNORM);
  if ((r16g16b16a16_unorm_properties.optimalTilingFeatures & norm16_required_features) !=
      norm16_required_features) {
    host_format_16_16_16_16.format_unsigned.load_shader = kLoadShaderIndexRGBA16UNormToFloat;
    host_format_16_16_16_16.format_unsigned.format = VK_FORMAT_R16G16B16A16_SFLOAT;
  }
  assert_true(host_format_16_16_16_16.format_signed.format == VK_FORMAT_R16G16B16A16_SNORM);
  if ((r16g16b16a16_snorm_properties.optimalTilingFeatures & norm16_required_features) !=
      norm16_required_features) {
    host_format_16_16_16_16.format_signed.load_shader = kLoadShaderIndexRGBA16SNormToFloat;
    host_format_16_16_16_16.format_signed.format = VK_FORMAT_R16G16B16A16_SFLOAT;
  }
  host_format_16_16_16_16.unsigned_signed_compatible =
      (host_format_16_16_16_16.format_unsigned.format == VK_FORMAT_R16G16B16A16_UNORM &&
       host_format_16_16_16_16.format_signed.format == VK_FORMAT_R16G16B16A16_SNORM) ||
      (host_format_16_16_16_16.format_unsigned.format == VK_FORMAT_R16G16B16A16_SFLOAT &&
       host_format_16_16_16_16.format_signed.format == VK_FORMAT_R16G16B16A16_SFLOAT);

  // Normalize format information structures.
  for (size_t i = 0; i < rex::countof(host_formats_); ++i) {
    HostFormatPair& host_format = host_formats_[i];
    // load_shader_index is left uninitialized for the tail (non-existent
    // formats), kLoadShaderIndexUnknown may be non-zero, and format support may
    // be disabled by setting the format to VK_FORMAT_UNDEFINED.
    if (host_format.format_unsigned.format == VK_FORMAT_UNDEFINED) {
      host_format.format_unsigned.load_shader = kLoadShaderIndexUnknown;
    }
    assert_false(host_format.format_unsigned.load_shader == kLoadShaderIndexUnknown &&
                 host_format.format_unsigned.format != VK_FORMAT_UNDEFINED);
    if (host_format.format_unsigned.load_shader == kLoadShaderIndexUnknown) {
      host_format.format_unsigned.format = VK_FORMAT_UNDEFINED;
      // Surely known it's unsupported with these two conditions.
      host_format.format_unsigned.linear_filterable = false;
    }
    if (host_format.format_signed.format == VK_FORMAT_UNDEFINED) {
      host_format.format_signed.load_shader = kLoadShaderIndexUnknown;
    }
    assert_false(host_format.format_signed.load_shader == kLoadShaderIndexUnknown &&
                 host_format.format_signed.format != VK_FORMAT_UNDEFINED);
    if (host_format.format_signed.load_shader == kLoadShaderIndexUnknown) {
      host_format.format_signed.format = VK_FORMAT_UNDEFINED;
      // Surely known it's unsupported with these two conditions.
      host_format.format_signed.linear_filterable = false;
    }

    // Check if the formats are supported and are linear-filterable.
    if (host_format.format_unsigned.format != VK_FORMAT_UNDEFINED) {
      ifn.vkGetPhysicalDeviceFormatProperties(physical_device, host_format.format_unsigned.format,
                                              &format_properties);
      if (format_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) {
        host_format.format_unsigned.linear_filterable =
            (format_properties.optimalTilingFeatures &
             VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
      } else {
        host_format.format_unsigned.format = VK_FORMAT_UNDEFINED;
        host_format.format_unsigned.load_shader = kLoadShaderIndexUnknown;
        host_format.format_unsigned.linear_filterable = false;
      }
    }
    if (host_format.format_signed.format != VK_FORMAT_UNDEFINED) {
      ifn.vkGetPhysicalDeviceFormatProperties(physical_device, host_format.format_signed.format,
                                              &format_properties);
      if (format_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) {
        host_format.format_signed.linear_filterable =
            (format_properties.optimalTilingFeatures &
             VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
      } else {
        host_format.format_signed.format = VK_FORMAT_UNDEFINED;
        host_format.format_signed.load_shader = kLoadShaderIndexUnknown;
        host_format.format_signed.linear_filterable = false;
      }
    }

    // Log which formats are not supported or supported via fallbacks.
    const HostFormatPair& best_host_format = kBestHostFormats[i];
    const char* guest_format_name = FormatInfo::Get(xenos::TextureFormat(i))->name;
    if (best_host_format.format_unsigned.format != VK_FORMAT_UNDEFINED) {
      assert_not_null(guest_format_name);
      if (host_format.format_unsigned.format != VK_FORMAT_UNDEFINED) {
        if (host_format.format_unsigned.format != best_host_format.format_unsigned.format) {
          REXGPU_INFO(
              "VulkanTextureCache: Format {} (unsigned) is supported via a "
              "fallback format (using the Vulkan format {} instead of the "
              "preferred {})",
              guest_format_name, uint32_t(host_format.format_unsigned.format),
              uint32_t(best_host_format.format_unsigned.format));
        }
      } else {
        REXGPU_INFO(
            "VulkanTextureCache: Format {} (unsigned) is not supported by the "
            "device (preferred Vulkan format is {})",
            guest_format_name, uint32_t(best_host_format.format_unsigned.format));
      }
    }
    if (best_host_format.format_signed.format != VK_FORMAT_UNDEFINED) {
      assert_not_null(guest_format_name);
      if (host_format.format_signed.format != VK_FORMAT_UNDEFINED) {
        if (host_format.format_signed.format != best_host_format.format_signed.format) {
          REXGPU_INFO(
              "VulkanTextureCache: Format {} (signed) is supported via a "
              "fallback format (using the Vulkan format {} instead of the "
              "preferred {})",
              guest_format_name, uint32_t(host_format.format_signed.format),
              uint32_t(best_host_format.format_signed.format));
        }
      } else {
        REXGPU_INFO(
            "VulkanTextureCache: Format {} (signed) is not supported by the "
            "device (preferred Vulkan format is {})",
            guest_format_name, uint32_t(best_host_format.format_signed.format));
      }
    }

    // Signednesses with different load shaders must have the data loaded
    // differently, therefore can't share the image even if the format is the
    // same. Also, if there's only one version, simplify the logic - there can't
    // be compatibility between two formats when one of them is undefined.
    if (host_format.format_unsigned.format != VK_FORMAT_UNDEFINED &&
        host_format.format_signed.format != VK_FORMAT_UNDEFINED) {
      if (host_format.format_unsigned.load_shader == host_format.format_signed.load_shader) {
        if (host_format.format_unsigned.format == host_format.format_signed.format) {
          // Same format after all the fallbacks - force compatibilty.
          host_format.unsigned_signed_compatible = true;
        }
      } else {
        host_format.unsigned_signed_compatible = false;
      }
      // Formats within the same compatibility class must have the same block
      // size, though the fallbacks are configured incorrectly if that's not the
      // case (since such formats just can't be in one compatibility class).
      assert_false(host_format.unsigned_signed_compatible &&
                   host_format.format_unsigned.block_compressed !=
                       host_format.format_signed.block_compressed);
      if (host_format.unsigned_signed_compatible &&
          host_format.format_unsigned.block_compressed !=
              host_format.format_signed.block_compressed) {
        host_format.unsigned_signed_compatible = false;
      }
    } else {
      host_format.unsigned_signed_compatible = false;
    }
  }

  // Load pipeline layout.

  VkDescriptorSetLayout load_descriptor_set_layouts[kLoadDescriptorSetCount] = {};
  VkDescriptorSetLayout load_descriptor_set_layout_storage_buffer =
      command_processor_.GetSingleTransientDescriptorLayout(
          VulkanCommandProcessor::SingleTransientDescriptorLayout ::kStorageBufferCompute);
  assert_true(load_descriptor_set_layout_storage_buffer != VK_NULL_HANDLE);
  load_descriptor_set_layouts[kLoadDescriptorSetIndexDestination] =
      load_descriptor_set_layout_storage_buffer;
  load_descriptor_set_layouts[kLoadDescriptorSetIndexSource] =
      load_descriptor_set_layout_storage_buffer;
  VkPushConstantRange load_pipeline_layout_push_constant_range;
  load_pipeline_layout_push_constant_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  load_pipeline_layout_push_constant_range.offset = 0;
  load_pipeline_layout_push_constant_range.size = sizeof(LoadConstants);
  VkPipelineLayoutCreateInfo load_pipeline_layout_create_info;
  load_pipeline_layout_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  load_pipeline_layout_create_info.pNext = nullptr;
  load_pipeline_layout_create_info.flags = 0;
  load_pipeline_layout_create_info.setLayoutCount = kLoadDescriptorSetCount;
  load_pipeline_layout_create_info.pSetLayouts = load_descriptor_set_layouts;
  load_pipeline_layout_create_info.pushConstantRangeCount = 1;
  load_pipeline_layout_create_info.pPushConstantRanges = &load_pipeline_layout_push_constant_range;
  if (dfn.vkCreatePipelineLayout(device, &load_pipeline_layout_create_info, nullptr,
                                 &load_pipeline_layout_)) {
    REXGPU_ERROR("VulkanTexture: Failed to create the texture load pipeline layout");
    return false;
  }

  // If the whole shared memory buffer fits within maxStorageBufferRange, create
  // a persistent descriptor set binding it for texture load sources, so
  // per-load transient source descriptors don't need to be allocated and
  // written. The texture's byte offset is passed via guest_offset instead, as
  // on Direct3D 12. When the buffer doesn't fit, the per-load sub-range
  // descriptors are used.
  if (device_properties.maxStorageBufferRange >= SharedMemory::kBufferSize) {
    VkDescriptorPoolSize shared_memory_persistent_pool_size;
    shared_memory_persistent_pool_size.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    shared_memory_persistent_pool_size.descriptorCount = 1;
    VkDescriptorPoolCreateInfo shared_memory_persistent_pool_create_info;
    shared_memory_persistent_pool_create_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    shared_memory_persistent_pool_create_info.pNext = nullptr;
    shared_memory_persistent_pool_create_info.flags = 0;
    shared_memory_persistent_pool_create_info.maxSets = 1;
    shared_memory_persistent_pool_create_info.poolSizeCount = 1;
    shared_memory_persistent_pool_create_info.pPoolSizes = &shared_memory_persistent_pool_size;
    if (dfn.vkCreateDescriptorPool(device, &shared_memory_persistent_pool_create_info, nullptr,
                                   &shared_memory_persistent_descriptor_pool_) == VK_SUCCESS) {
      VkDescriptorSetAllocateInfo shared_memory_persistent_set_allocate_info;
      shared_memory_persistent_set_allocate_info.sType =
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
      shared_memory_persistent_set_allocate_info.pNext = nullptr;
      shared_memory_persistent_set_allocate_info.descriptorPool =
          shared_memory_persistent_descriptor_pool_;
      shared_memory_persistent_set_allocate_info.descriptorSetCount = 1;
      shared_memory_persistent_set_allocate_info.pSetLayouts =
          &load_descriptor_set_layout_storage_buffer;
      if (dfn.vkAllocateDescriptorSets(device, &shared_memory_persistent_set_allocate_info,
                                       &shared_memory_persistent_descriptor_set_) == VK_SUCCESS) {
        VkDescriptorBufferInfo shared_memory_persistent_buffer_info;
        shared_memory_persistent_buffer_info.buffer =
            static_cast<VulkanSharedMemory&>(shared_memory()).buffer();
        shared_memory_persistent_buffer_info.offset = 0;
        shared_memory_persistent_buffer_info.range = SharedMemory::kBufferSize;
        VkWriteDescriptorSet shared_memory_persistent_write;
        shared_memory_persistent_write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        shared_memory_persistent_write.pNext = nullptr;
        shared_memory_persistent_write.dstSet = shared_memory_persistent_descriptor_set_;
        shared_memory_persistent_write.dstBinding = 0;
        shared_memory_persistent_write.dstArrayElement = 0;
        shared_memory_persistent_write.descriptorCount = 1;
        shared_memory_persistent_write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        shared_memory_persistent_write.pImageInfo = nullptr;
        shared_memory_persistent_write.pBufferInfo = &shared_memory_persistent_buffer_info;
        shared_memory_persistent_write.pTexelBufferView = nullptr;
        dfn.vkUpdateDescriptorSets(device, 1, &shared_memory_persistent_write, 0, nullptr);
      } else {
        dfn.vkDestroyDescriptorPool(device, shared_memory_persistent_descriptor_pool_, nullptr);
        shared_memory_persistent_descriptor_pool_ = VK_NULL_HANDLE;
        shared_memory_persistent_descriptor_set_ = VK_NULL_HANDLE;
      }
    }
  }

  // Load pipelines, only the ones needed for the formats that will be used.

  bool load_shaders_needed[kLoadShaderCount] = {};
  auto mark_host_format_pair_load_shaders_needed = [&](const HostFormatPair& host_format_pair) {
    if (host_format_pair.format_unsigned.load_shader != kLoadShaderIndexUnknown) {
      load_shaders_needed[host_format_pair.format_unsigned.load_shader] = true;
    }
    if (host_format_pair.format_signed.load_shader != kLoadShaderIndexUnknown) {
      load_shaders_needed[host_format_pair.format_signed.load_shader] = true;
    }
  };
  for (size_t i = 0; i < rex::countof(host_formats_); ++i) {
    mark_host_format_pair_load_shaders_needed(host_formats_[i]);
  }
  mark_host_format_pair_load_shaders_needed(kHostFormatGBGRUnaligned);
  mark_host_format_pair_load_shaders_needed(kHostFormatBGRGUnaligned);
  mark_host_format_pair_load_shaders_needed(kHostFormatDXT1Unaligned);
  mark_host_format_pair_load_shaders_needed(kHostFormatDXT2_3Unaligned);
  mark_host_format_pair_load_shaders_needed(kHostFormatDXT4_5Unaligned);
  mark_host_format_pair_load_shaders_needed(kHostFormatDXNUnaligned);
  mark_host_format_pair_load_shaders_needed(kHostFormatDXT5AUnaligned);

  std::pair<const uint32_t*, size_t> load_shader_code[kLoadShaderCount] = {};
  load_shader_code[kLoadShaderIndex8bpb] =
      std::make_pair(shaders::texture_load_8bpb_cs, sizeof(shaders::texture_load_8bpb_cs));
  load_shader_code[kLoadShaderIndex16bpb] =
      std::make_pair(shaders::texture_load_16bpb_cs, sizeof(shaders::texture_load_16bpb_cs));
  load_shader_code[kLoadShaderIndex32bpb] =
      std::make_pair(shaders::texture_load_32bpb_cs, sizeof(shaders::texture_load_32bpb_cs));
  load_shader_code[kLoadShaderIndex64bpb] =
      std::make_pair(shaders::texture_load_64bpb_cs, sizeof(shaders::texture_load_64bpb_cs));
  load_shader_code[kLoadShaderIndex128bpb] =
      std::make_pair(shaders::texture_load_128bpb_cs, sizeof(shaders::texture_load_128bpb_cs));
  load_shader_code[kLoadShaderIndexR5G5B5A1ToB5G5R5A1] =
      std::make_pair(shaders::texture_load_r5g5b5a1_b5g5r5a1_cs,
                     sizeof(shaders::texture_load_r5g5b5a1_b5g5r5a1_cs));
  load_shader_code[kLoadShaderIndexR5G6B5ToB5G6R5] = std::make_pair(
      shaders::texture_load_r5g6b5_b5g6r5_cs, sizeof(shaders::texture_load_r5g6b5_b5g6r5_cs));
  load_shader_code[kLoadShaderIndexR5G6B5ToRGBA8] = std::make_pair(
      shaders::texture_load_r5g6b5_rgba8_cs, sizeof(shaders::texture_load_r5g6b5_rgba8_cs));
  load_shader_code[kLoadShaderIndexR5G5B6ToB5G6R5WithRBGASwizzle] =
      std::make_pair(shaders::texture_load_r5g5b6_b5g6r5_swizzle_rbga_cs,
                     sizeof(shaders::texture_load_r5g5b6_b5g6r5_swizzle_rbga_cs));
  load_shader_code[kLoadShaderIndexRGBA4ToARGB4] =
      std::make_pair(shaders::texture_load_r4g4b4a4_a4r4g4b4_cs,
                     sizeof(shaders::texture_load_r4g4b4a4_a4r4g4b4_cs));
  load_shader_code[kLoadShaderIndexRGBA4ToRGBA8] = std::make_pair(
      shaders::texture_load_r4g4b4a4_rgba8_cs, sizeof(shaders::texture_load_r4g4b4a4_rgba8_cs));
  load_shader_code[kLoadShaderIndexGBGR8ToRGB8] = std::make_pair(
      shaders::texture_load_gbgr8_rgb8_cs, sizeof(shaders::texture_load_gbgr8_rgb8_cs));
  load_shader_code[kLoadShaderIndexBGRG8ToRGB8] = std::make_pair(
      shaders::texture_load_bgrg8_rgb8_cs, sizeof(shaders::texture_load_bgrg8_rgb8_cs));
  load_shader_code[kLoadShaderIndexR10G11B11ToRGBA16] = std::make_pair(
      shaders::texture_load_r10g11b11_rgba16_cs, sizeof(shaders::texture_load_r10g11b11_rgba16_cs));
  load_shader_code[kLoadShaderIndexR10G11B11ToRGBA16SNorm] =
      std::make_pair(shaders::texture_load_r10g11b11_rgba16_snorm_cs,
                     sizeof(shaders::texture_load_r10g11b11_rgba16_snorm_cs));
  load_shader_code[kLoadShaderIndexR11G11B10ToRGBA16] = std::make_pair(
      shaders::texture_load_r11g11b10_rgba16_cs, sizeof(shaders::texture_load_r11g11b10_rgba16_cs));
  load_shader_code[kLoadShaderIndexR11G11B10ToRGBA16SNorm] =
      std::make_pair(shaders::texture_load_r11g11b10_rgba16_snorm_cs,
                     sizeof(shaders::texture_load_r11g11b10_rgba16_snorm_cs));
  load_shader_code[kLoadShaderIndexR16UNormToFloat] = std::make_pair(
      shaders::texture_load_r16_unorm_float_cs, sizeof(shaders::texture_load_r16_unorm_float_cs));
  load_shader_code[kLoadShaderIndexR16SNormToFloat] = std::make_pair(
      shaders::texture_load_r16_snorm_float_cs, sizeof(shaders::texture_load_r16_snorm_float_cs));
  load_shader_code[kLoadShaderIndexRG16UNormToFloat] = std::make_pair(
      shaders::texture_load_rg16_unorm_float_cs, sizeof(shaders::texture_load_rg16_unorm_float_cs));
  load_shader_code[kLoadShaderIndexRG16SNormToFloat] = std::make_pair(
      shaders::texture_load_rg16_snorm_float_cs, sizeof(shaders::texture_load_rg16_snorm_float_cs));
  load_shader_code[kLoadShaderIndexRGBA16UNormToFloat] =
      std::make_pair(shaders::texture_load_rgba16_unorm_float_cs,
                     sizeof(shaders::texture_load_rgba16_unorm_float_cs));
  load_shader_code[kLoadShaderIndexRGBA16SNormToFloat] =
      std::make_pair(shaders::texture_load_rgba16_snorm_float_cs,
                     sizeof(shaders::texture_load_rgba16_snorm_float_cs));
  load_shader_code[kLoadShaderIndexDXT1ToRGBA8] = std::make_pair(
      shaders::texture_load_dxt1_rgba8_cs, sizeof(shaders::texture_load_dxt1_rgba8_cs));
  load_shader_code[kLoadShaderIndexDXT3ToRGBA8] = std::make_pair(
      shaders::texture_load_dxt3_rgba8_cs, sizeof(shaders::texture_load_dxt3_rgba8_cs));
  load_shader_code[kLoadShaderIndexDXT5ToRGBA8] = std::make_pair(
      shaders::texture_load_dxt5_rgba8_cs, sizeof(shaders::texture_load_dxt5_rgba8_cs));
  load_shader_code[kLoadShaderIndexDXNToRG8] =
      std::make_pair(shaders::texture_load_dxn_rg8_cs, sizeof(shaders::texture_load_dxn_rg8_cs));
  load_shader_code[kLoadShaderIndexDXT3A] =
      std::make_pair(shaders::texture_load_dxt3a_cs, sizeof(shaders::texture_load_dxt3a_cs));
  load_shader_code[kLoadShaderIndexDXT3AAs1111ToARGB4] =
      std::make_pair(shaders::texture_load_dxt3aas1111_argb4_cs,
                     sizeof(shaders::texture_load_dxt3aas1111_argb4_cs));
  load_shader_code[kLoadShaderIndexDXT5AToR8] =
      std::make_pair(shaders::texture_load_dxt5a_r8_cs, sizeof(shaders::texture_load_dxt5a_r8_cs));
  load_shader_code[kLoadShaderIndexCTX1] =
      std::make_pair(shaders::texture_load_ctx1_cs, sizeof(shaders::texture_load_ctx1_cs));
  load_shader_code[kLoadShaderIndexDepthUnorm] = std::make_pair(
      shaders::texture_load_depth_unorm_cs, sizeof(shaders::texture_load_depth_unorm_cs));
  load_shader_code[kLoadShaderIndexDepthFloat] = std::make_pair(
      shaders::texture_load_depth_float_cs, sizeof(shaders::texture_load_depth_float_cs));
  std::pair<const uint32_t*, size_t> load_shader_code_scaled[kLoadShaderCount] = {};
  if (IsDrawResolutionScaled()) {
    load_shader_code_scaled[kLoadShaderIndex8bpb] = std::make_pair(
        shaders::texture_load_8bpb_scaled_cs, sizeof(shaders::texture_load_8bpb_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndex16bpb] = std::make_pair(
        shaders::texture_load_16bpb_scaled_cs, sizeof(shaders::texture_load_16bpb_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndex32bpb] = std::make_pair(
        shaders::texture_load_32bpb_scaled_cs, sizeof(shaders::texture_load_32bpb_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndex64bpb] = std::make_pair(
        shaders::texture_load_64bpb_scaled_cs, sizeof(shaders::texture_load_64bpb_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndex128bpb] = std::make_pair(
        shaders::texture_load_128bpb_scaled_cs, sizeof(shaders::texture_load_128bpb_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexR5G5B5A1ToB5G5R5A1] =
        std::make_pair(shaders::texture_load_r5g5b5a1_b5g5r5a1_scaled_cs,
                       sizeof(shaders::texture_load_r5g5b5a1_b5g5r5a1_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexR5G6B5ToB5G6R5] =
        std::make_pair(shaders::texture_load_r5g6b5_b5g6r5_scaled_cs,
                       sizeof(shaders::texture_load_r5g6b5_b5g6r5_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexR5G6B5ToRGBA8] =
        std::make_pair(shaders::texture_load_r5g6b5_rgba8_scaled_cs,
                       sizeof(shaders::texture_load_r5g6b5_rgba8_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexR5G5B6ToB5G6R5WithRBGASwizzle] =
        std::make_pair(shaders::texture_load_r5g5b6_b5g6r5_swizzle_rbga_scaled_cs,
                       sizeof(shaders::texture_load_r5g5b6_b5g6r5_swizzle_rbga_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexRGBA4ToARGB4] =
        std::make_pair(shaders::texture_load_r4g4b4a4_a4r4g4b4_scaled_cs,
                       sizeof(shaders::texture_load_r4g4b4a4_a4r4g4b4_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexRGBA4ToRGBA8] =
        std::make_pair(shaders::texture_load_r4g4b4a4_rgba8_scaled_cs,
                       sizeof(shaders::texture_load_r4g4b4a4_rgba8_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexR10G11B11ToRGBA16] =
        std::make_pair(shaders::texture_load_r10g11b11_rgba16_scaled_cs,
                       sizeof(shaders::texture_load_r10g11b11_rgba16_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexR10G11B11ToRGBA16SNorm] =
        std::make_pair(shaders::texture_load_r10g11b11_rgba16_snorm_scaled_cs,
                       sizeof(shaders::texture_load_r10g11b11_rgba16_snorm_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexR11G11B10ToRGBA16] =
        std::make_pair(shaders::texture_load_r11g11b10_rgba16_scaled_cs,
                       sizeof(shaders::texture_load_r11g11b10_rgba16_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexR11G11B10ToRGBA16SNorm] =
        std::make_pair(shaders::texture_load_r11g11b10_rgba16_snorm_scaled_cs,
                       sizeof(shaders::texture_load_r11g11b10_rgba16_snorm_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexR16UNormToFloat] =
        std::make_pair(shaders::texture_load_r16_unorm_float_scaled_cs,
                       sizeof(shaders::texture_load_r16_unorm_float_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexR16SNormToFloat] =
        std::make_pair(shaders::texture_load_r16_snorm_float_scaled_cs,
                       sizeof(shaders::texture_load_r16_snorm_float_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexRG16UNormToFloat] =
        std::make_pair(shaders::texture_load_rg16_unorm_float_scaled_cs,
                       sizeof(shaders::texture_load_rg16_unorm_float_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexRG16SNormToFloat] =
        std::make_pair(shaders::texture_load_rg16_snorm_float_scaled_cs,
                       sizeof(shaders::texture_load_rg16_snorm_float_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexRGBA16UNormToFloat] =
        std::make_pair(shaders::texture_load_rgba16_unorm_float_scaled_cs,
                       sizeof(shaders::texture_load_rgba16_unorm_float_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexRGBA16SNormToFloat] =
        std::make_pair(shaders::texture_load_rgba16_snorm_float_scaled_cs,
                       sizeof(shaders::texture_load_rgba16_snorm_float_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexDepthUnorm] =
        std::make_pair(shaders::texture_load_depth_unorm_scaled_cs,
                       sizeof(shaders::texture_load_depth_unorm_scaled_cs));
    load_shader_code_scaled[kLoadShaderIndexDepthFloat] =
        std::make_pair(shaders::texture_load_depth_float_scaled_cs,
                       sizeof(shaders::texture_load_depth_float_scaled_cs));
  }

  for (size_t i = 0; i < kLoadShaderCount; ++i) {
    if (!load_shaders_needed[i]) {
      continue;
    }
    const std::pair<const uint32_t*, size_t>& current_load_shader_code = load_shader_code[i];
    assert_not_null(current_load_shader_code.first);
    load_pipelines_[i] = ui::vulkan::util::CreateComputePipeline(
        vulkan_device, load_pipeline_layout_, current_load_shader_code.first,
        current_load_shader_code.second);
    if (load_pipelines_[i] == VK_NULL_HANDLE) {
      REXGPU_ERROR(
          "VulkanTextureCache: Failed to create the texture loading pipeline "
          "for shader {}",
          i);
      return false;
    }
    if (IsDrawResolutionScaled()) {
      const std::pair<const uint32_t*, size_t>& current_load_shader_code_scaled =
          load_shader_code_scaled[i];
      if (current_load_shader_code_scaled.first) {
        load_pipelines_scaled_[i] = ui::vulkan::util::CreateComputePipeline(
            vulkan_device, load_pipeline_layout_, current_load_shader_code_scaled.first,
            current_load_shader_code_scaled.second);
        if (load_pipelines_scaled_[i] == VK_NULL_HANDLE) {
          REXGPU_ERROR(
              "VulkanTextureCache: Failed to create the resolution-scaled "
              "texture loading pipeline for shader {}",
              i);
          return false;
        }
      }
    }
  }

  // vulkan_texture_load_direct. Without what it needs, loads go through the
  // scratch buffer as usual.
  if (IsDrawResolutionScaled() && REXCVAR_GET(vulkan_texture_load_direct)) {
    const char* direct_load_unavailable = nullptr;
    if (device_properties.apiVersion < VK_API_VERSION_1_1) {
      // VK_IMAGE_CREATE_EXTENDED_USAGE_BIT and VkImageViewUsageCreateInfo.
      direct_load_unavailable = "Vulkan 1.1 is required";
    } else {
      for (VkFormat view_format : kDirectLoadViewFormats) {
        VkFormatProperties view_format_properties;
        ifn.vkGetPhysicalDeviceFormatProperties(physical_device, view_format,
                                                &view_format_properties);
        if (!(view_format_properties.optimalTilingFeatures &
              VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
          direct_load_unavailable = "no storage image support for its view formats";
        }
      }
    }
    if (!direct_load_unavailable) {
      VkDescriptorSetLayoutBinding direct_load_binding;
      direct_load_binding.binding = 0;
      direct_load_binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      direct_load_binding.descriptorCount = 1;
      direct_load_binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
      direct_load_binding.pImmutableSamplers = nullptr;
      VkDescriptorSetLayoutCreateInfo direct_load_set_layout_create_info = {};
      direct_load_set_layout_create_info.sType =
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
      direct_load_set_layout_create_info.bindingCount = 1;
      direct_load_set_layout_create_info.pBindings = &direct_load_binding;
      // Set 0 is the image instead of the destination buffer, set 1 the
      // source as for the other load shaders.
      VkDescriptorSetLayout direct_load_set_layouts[kLoadDescriptorSetCount] = {};
      if (dfn.vkCreateDescriptorSetLayout(device, &direct_load_set_layout_create_info, nullptr,
                                          &direct_load_descriptor_set_layout_) != VK_SUCCESS) {
        direct_load_unavailable = "failed to create its descriptor set layout";
      } else {
        direct_load_set_layouts[kLoadDescriptorSetIndexDestination] =
            direct_load_descriptor_set_layout_;
        direct_load_set_layouts[kLoadDescriptorSetIndexSource] =
            load_descriptor_set_layout_storage_buffer;
        VkPipelineLayoutCreateInfo direct_load_pipeline_layout_create_info =
            load_pipeline_layout_create_info;
        direct_load_pipeline_layout_create_info.pSetLayouts = direct_load_set_layouts;
        if (dfn.vkCreatePipelineLayout(device, &direct_load_pipeline_layout_create_info, nullptr,
                                       &direct_load_pipeline_layout_) != VK_SUCCESS) {
          direct_load_unavailable = "failed to create its pipeline layout";
        }
      }
    }
    if (!direct_load_unavailable) {
      const std::pair<const uint32_t*, size_t> direct_load_shader_code[] = {
          {shaders::texture_load_32bpb_scaled_direct_cs,
           sizeof(shaders::texture_load_32bpb_scaled_direct_cs)},
          {shaders::texture_load_64bpb_scaled_direct_cs,
           sizeof(shaders::texture_load_64bpb_scaled_direct_cs)},
      };
      for (size_t i = 0; i < kDirectLoadKindCount; ++i) {
        direct_load_pipelines_[i] = ui::vulkan::util::CreateComputePipeline(
            vulkan_device, direct_load_pipeline_layout_, direct_load_shader_code[i].first,
            direct_load_shader_code[i].second);
        if (direct_load_pipelines_[i] == VK_NULL_HANDLE) {
          direct_load_unavailable = "failed to create its pipelines";
        }
      }
    }
    if (direct_load_unavailable) {
      REXGPU_WARN("vulkan_texture_load_direct is off: {}", direct_load_unavailable);
    } else {
      direct_load_enabled_ = true;
      REXGPU_INFO(
          "vulkan_texture_load_direct: resolution-scaled 32bpb and 64bpb textures are loaded "
          "straight into their images");
    }
  }

  // Use true null descriptors when supported; otherwise, keep compatibility
  // fallback null images.
  if (device_properties.nullDescriptor) {
    null_images_cleared_ = true;
  } else {
    // Null images as a replacement for unneeded bindings and for bindings for
    // which the real image hasn't been created.
    VkImageCreateInfo null_image_create_info;
    null_image_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    null_image_create_info.pNext = nullptr;
    null_image_create_info.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    null_image_create_info.imageType = VK_IMAGE_TYPE_2D;
    // Match D3D12 null SRV behavior: invalid fetch constants read (0, 0, 0, 0).
    null_image_create_info.format = kInvalidTextureFetchFallbackFormat;
    null_image_create_info.extent.width = 1;
    null_image_create_info.extent.height = 1;
    null_image_create_info.extent.depth = 1;
    null_image_create_info.mipLevels = 1;
    null_image_create_info.arrayLayers = 6;
    null_image_create_info.samples = VK_SAMPLE_COUNT_1_BIT;
    null_image_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    null_image_create_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    null_image_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    null_image_create_info.queueFamilyIndexCount = 0;
    null_image_create_info.pQueueFamilyIndices = nullptr;
    null_image_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (dfn.vkCreateImage(device, &null_image_create_info, nullptr, &null_image_2d_array_cube_) !=
        VK_SUCCESS) {
      REXGPU_ERROR(
          "VulkanTextureCache: Failed to create the null 2D array and cube "
          "image");
      return false;
    }

    null_image_create_info.flags &= ~VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    null_image_create_info.imageType = VK_IMAGE_TYPE_3D;
    null_image_create_info.arrayLayers = 1;
    if (dfn.vkCreateImage(device, &null_image_create_info, nullptr, &null_image_3d_) !=
        VK_SUCCESS) {
      REXGPU_ERROR("VulkanTextureCache: Failed to create the null 3D image");
      return false;
    }

    VkMemoryRequirements null_image_memory_requirements_2d_array_cube_;
    dfn.vkGetImageMemoryRequirements(device, null_image_2d_array_cube_,
                                     &null_image_memory_requirements_2d_array_cube_);
    VkMemoryRequirements null_image_memory_requirements_3d_;
    dfn.vkGetImageMemoryRequirements(device, null_image_3d_, &null_image_memory_requirements_3d_);
    uint32_t null_image_memory_type_common = ui::vulkan::util::ChooseMemoryType(
        vulkan_device->memory_types(),
        null_image_memory_requirements_2d_array_cube_.memoryTypeBits &
            null_image_memory_requirements_3d_.memoryTypeBits,
        ui::vulkan::util::MemoryPurpose::kDeviceLocal);
    if (null_image_memory_type_common != UINT32_MAX) {
      // Place both null images in one memory allocation because maximum total
      // memory allocation count is limited.
      VkDeviceSize null_image_memory_offset_3d_ =
          rex::align(null_image_memory_requirements_2d_array_cube_.size,
                     std::max(null_image_memory_requirements_3d_.alignment, VkDeviceSize(1)));
      VkMemoryAllocateInfo null_image_memory_allocate_info;
      null_image_memory_allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
      null_image_memory_allocate_info.pNext = nullptr;
      null_image_memory_allocate_info.allocationSize =
          null_image_memory_offset_3d_ + null_image_memory_requirements_3d_.size;
      null_image_memory_allocate_info.memoryTypeIndex = null_image_memory_type_common;
      if (dfn.vkAllocateMemory(device, &null_image_memory_allocate_info, nullptr,
                               &null_images_memory_[0]) != VK_SUCCESS) {
        REXGPU_ERROR(
            "VulkanTextureCache: Failed to allocate the memory for the null "
            "images");
        return false;
      }
      if (dfn.vkBindImageMemory(device, null_image_2d_array_cube_, null_images_memory_[0], 0) !=
          VK_SUCCESS) {
        REXGPU_ERROR(
            "VulkanTextureCache: Failed to bind the memory to the null 2D array "
            "and cube image");
        return false;
      }
      if (dfn.vkBindImageMemory(device, null_image_3d_, null_images_memory_[0],
                                null_image_memory_offset_3d_) != VK_SUCCESS) {
        REXGPU_ERROR("VulkanTextureCache: Failed to bind the memory to the null 3D image");
        return false;
      }
    } else {
      // Place each null image in separate allocations.
      const uint32_t null_image_memory_type_2d_array_cube = ui::vulkan::util::ChooseMemoryType(
          vulkan_device->memory_types(),
          null_image_memory_requirements_2d_array_cube_.memoryTypeBits,
          ui::vulkan::util::MemoryPurpose::kDeviceLocal);
      const uint32_t null_image_memory_type_3d = ui::vulkan::util::ChooseMemoryType(
          vulkan_device->memory_types(), null_image_memory_requirements_3d_.memoryTypeBits,
          ui::vulkan::util::MemoryPurpose::kDeviceLocal);
      if (null_image_memory_type_2d_array_cube == UINT32_MAX ||
          null_image_memory_type_3d == UINT32_MAX) {
        REXGPU_ERROR(
            "VulkanTextureCache: Failed to get the memory types for the null "
            "images");
        return false;
      }

      VkMemoryAllocateInfo null_image_memory_allocate_info;
      VkMemoryAllocateInfo* null_image_memory_allocate_info_last = &null_image_memory_allocate_info;
      null_image_memory_allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
      null_image_memory_allocate_info.pNext = nullptr;
      null_image_memory_allocate_info.allocationSize =
          null_image_memory_requirements_2d_array_cube_.size;
      null_image_memory_allocate_info.memoryTypeIndex = null_image_memory_type_2d_array_cube;
      VkMemoryDedicatedAllocateInfo null_image_memory_dedicated_allocate_info;
      if (vulkan_device->extensions().ext_1_1_KHR_dedicated_allocation) {
        null_image_memory_allocate_info_last->pNext = &null_image_memory_dedicated_allocate_info;
        null_image_memory_allocate_info_last =
            reinterpret_cast<VkMemoryAllocateInfo*>(&null_image_memory_dedicated_allocate_info);
        null_image_memory_dedicated_allocate_info.sType =
            VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        null_image_memory_dedicated_allocate_info.pNext = nullptr;
        null_image_memory_dedicated_allocate_info.image = null_image_2d_array_cube_;
        null_image_memory_dedicated_allocate_info.buffer = VK_NULL_HANDLE;
      }
      if (dfn.vkAllocateMemory(device, &null_image_memory_allocate_info, nullptr,
                               &null_images_memory_[0]) != VK_SUCCESS) {
        REXGPU_ERROR(
            "VulkanTextureCache: Failed to allocate the memory for the null 2D "
            "array and cube image");
        return false;
      }
      if (dfn.vkBindImageMemory(device, null_image_2d_array_cube_, null_images_memory_[0], 0) !=
          VK_SUCCESS) {
        REXGPU_ERROR(
            "VulkanTextureCache: Failed to bind the memory to the null 2D array "
            "and cube image");
        return false;
      }

      null_image_memory_allocate_info.allocationSize = null_image_memory_requirements_3d_.size;
      null_image_memory_allocate_info.memoryTypeIndex = null_image_memory_type_3d;
      null_image_memory_dedicated_allocate_info.image = null_image_3d_;
      if (dfn.vkAllocateMemory(device, &null_image_memory_allocate_info, nullptr,
                               &null_images_memory_[1]) != VK_SUCCESS) {
        REXGPU_ERROR(
            "VulkanTextureCache: Failed to allocate the memory for the null 3D "
            "image");
        return false;
      }
      if (dfn.vkBindImageMemory(device, null_image_3d_, null_images_memory_[1], 0) != VK_SUCCESS) {
        REXGPU_ERROR("VulkanTextureCache: Failed to bind the memory to the null 3D image");
        return false;
      }
    }

    VkImageViewCreateInfo null_image_view_create_info;
    null_image_view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    null_image_view_create_info.pNext = nullptr;
    null_image_view_create_info.flags = 0;
    null_image_view_create_info.image = null_image_2d_array_cube_;
    null_image_view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    null_image_view_create_info.format = null_image_create_info.format;
    // Micro-optimization if this has any effect on the host GPU at all, use only
    // constant components instead of the real texels.
    VkComponentSwizzle null_image_view_swizzle = device_properties.imageViewFormatSwizzle
                                                     ? VK_COMPONENT_SWIZZLE_ZERO
                                                     : VK_COMPONENT_SWIZZLE_IDENTITY;
    null_image_view_create_info.components.r = null_image_view_swizzle;
    null_image_view_create_info.components.g = null_image_view_swizzle;
    null_image_view_create_info.components.b = null_image_view_swizzle;
    null_image_view_create_info.components.a = null_image_view_swizzle;
    null_image_view_create_info.subresourceRange = ui::vulkan::util::InitializeSubresourceRange(
        VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1);
    if (dfn.vkCreateImageView(device, &null_image_view_create_info, nullptr,
                              &null_image_view_2d_array_) != VK_SUCCESS) {
      REXGPU_ERROR("VulkanTextureCache: Failed to create the null 2D array image view");
      return false;
    }
    null_image_view_create_info.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
    null_image_view_create_info.subresourceRange.layerCount = 6;
    if (dfn.vkCreateImageView(device, &null_image_view_create_info, nullptr,
                              &null_image_view_cube_) != VK_SUCCESS) {
      REXGPU_ERROR("VulkanTextureCache: Failed to create the null cube image view");
      return false;
    }
    null_image_view_create_info.image = null_image_3d_;
    null_image_view_create_info.viewType = VK_IMAGE_VIEW_TYPE_3D;
    null_image_view_create_info.subresourceRange.layerCount = 1;
    if (dfn.vkCreateImageView(device, &null_image_view_create_info, nullptr,
                              &null_image_view_3d_) != VK_SUCCESS) {
      REXGPU_ERROR("VulkanTextureCache: Failed to create the null 3D image view");
      return false;
    }

    null_images_cleared_ = false;
  }

  // Samplers.

  // Some MoltenVK devices have a maximum of 2048, 1024, or even 96 samplers,
  // below Vulkan's minimum requirement of 4000.
  // Assuming that the current VulkanTextureCache is the only one on this
  // VkDevice (true in a regular emulation scenario), so taking over all the
  // allocation slots exclusively.
  // Also leaving a few slots for use by things like overlay applications.
  sampler_max_count_ =
      device_properties.maxSamplerAllocationCount - ui::vulkan::UISamplers::kSamplerCount - 16;

  if (device_properties.samplerAnisotropy) {
    max_anisotropy_ = xenos::AnisoFilter(
        uint32_t(xenos::AnisoFilter::kMax_1_1) +
        (31 - rex::lzcnt(uint32_t(
                  std::min(16.0f, std::max(1.0f, device_properties.maxSamplerAnisotropy))))));
  } else {
    max_anisotropy_ = xenos::AnisoFilter::kDisabled;
  }

  return true;
}

const VulkanTextureCache::HostFormatPair& VulkanTextureCache::GetHostFormatPair(
    TextureKey key) const {
  const HostFormatPair& host_format_pair = host_formats_[uint32_t(key.format)];
  if (!host_format_pair.format_unsigned.block_compressed &&
      !host_format_pair.format_signed.block_compressed) {
    return host_format_pair;
  }

  // Keep unaligned decompression selection aligned with D3D12 fallback behavior:
  // only select unaligned fallback mappings when block alignment is actually
  // violated for the current guest format.
  const FormatInfo* format_info = FormatInfo::Get(key.format);
  if (!(key.GetWidth() & (format_info->block_width - 1)) &&
      !(key.GetHeight() & (format_info->block_height - 1))) {
    return host_format_pair;
  }

  switch (key.format) {
    case xenos::TextureFormat::k_Cr_Y1_Cb_Y0_REP:
      return kHostFormatGBGRUnaligned;
    case xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP:
      return kHostFormatBGRGUnaligned;
    case xenos::TextureFormat::k_DXT1:
    case xenos::TextureFormat::k_DXT1_AS_16_16_16_16:
      return kHostFormatDXT1Unaligned;
    case xenos::TextureFormat::k_DXT2_3:
    case xenos::TextureFormat::k_DXT2_3_AS_16_16_16_16:
      return kHostFormatDXT2_3Unaligned;
    case xenos::TextureFormat::k_DXT4_5:
    case xenos::TextureFormat::k_DXT4_5_AS_16_16_16_16:
      return kHostFormatDXT4_5Unaligned;
    case xenos::TextureFormat::k_DXN:
      return kHostFormatDXNUnaligned;
    case xenos::TextureFormat::k_DXT5A:
      return kHostFormatDXT5AUnaligned;
    default:
      return host_format_pair;
  }
}

void VulkanTextureCache::GetTextureUsageMasks(VulkanTexture::Usage usage,
                                              VkPipelineStageFlags& stage_mask,
                                              VkAccessFlags& access_mask, VkImageLayout& layout) {
  stage_mask = 0;
  access_mask = 0;
  layout = VK_IMAGE_LAYOUT_UNDEFINED;
  switch (usage) {
    case VulkanTexture::Usage::kUndefined:
      break;
    case VulkanTexture::Usage::kTransferDestination:
      stage_mask = VK_PIPELINE_STAGE_TRANSFER_BIT;
      access_mask = VK_ACCESS_TRANSFER_WRITE_BIT;
      layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      break;
    case VulkanTexture::Usage::kGuestShaderSampled:
      stage_mask = guest_shader_pipeline_stages_;
      access_mask = VK_ACCESS_SHADER_READ_BIT;
      layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      break;
    case VulkanTexture::Usage::kSwapSampled:
      // The swap texture is likely to be used only for the presentation
      // post-processing passes, and not during emulation where it'd be used in
      // other stages.
      stage_mask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      access_mask = VK_ACCESS_SHADER_READ_BIT;
      layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      break;
    case VulkanTexture::Usage::kComputeWrite:
      stage_mask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      access_mask = VK_ACCESS_SHADER_WRITE_BIT;
      layout = VK_IMAGE_LAYOUT_GENERAL;
      break;
    case VulkanTexture::Usage::kTransferSource:
      stage_mask = VK_PIPELINE_STAGE_TRANSFER_BIT;
      access_mask = VK_ACCESS_TRANSFER_READ_BIT;
      layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      break;
  }
}

void VulkanTextureCache::TransitionTextureUsage(VulkanTexture& texture,
                                                VulkanTexture::Usage new_usage) {
  texture.MarkAsUsed();
  VulkanTexture::Usage old_usage = texture.SetUsage(new_usage);
  VkPipelineStageFlags src_stage_mask, dst_stage_mask;
  VkAccessFlags src_access_mask, dst_access_mask;
  VkImageLayout old_layout, new_layout;
  GetTextureUsageMasks(old_usage, src_stage_mask, src_access_mask, old_layout);
  GetTextureUsageMasks(new_usage, dst_stage_mask, dst_access_mask, new_layout);
  // Not skipped when the usage stays the same: two writes in a row (two loads
  // in one submission) must be ordered.
  command_processor_.PushImageMemoryBarrier(
      texture.image(), ui::vulkan::util::InitializeSubresourceRange(), src_stage_mask,
      dst_stage_mask, src_access_mask, dst_access_mask, old_layout, new_layout,
      VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, false);
}

int VulkanTextureCache::GetDirectLoadKind(TextureKey key) {
  if (!direct_load_enabled_ || !key.scaled_resolve || !key.tiled ||
      key.dimension != xenos::DataDimension::k2DOrStacked || key.GetDepthOrArraySize() != 1 ||
      key.mip_max_level != 0) {
    return -1;
  }
  const FormatInfo* format_info = FormatInfo::Get(key.format);
  if (format_info->block_width != 1 || format_info->block_height != 1) {
    return -1;
  }
  // The host format loads use, as LoadTextureDataFromResidentMemoryImpl
  // chooses it.
  const HostFormatPair& host_format_pair = GetHostFormatPair(key);
  bool host_format_is_signed;
  if (IsSignedVersionSeparateForFormat(key)) {
    host_format_is_signed = bool(key.signed_separate);
  } else {
    host_format_is_signed = host_format_pair.format_unsigned.load_shader == kLoadShaderIndexUnknown;
  }
  const HostFormat& host_format =
      host_format_is_signed ? host_format_pair.format_signed : host_format_pair.format_unsigned;
  if (host_format.block_compressed) {
    return -1;
  }
  int kind;
  uint32_t texel_size;
  switch (host_format.load_shader) {
    case kLoadShaderIndex32bpb:
      kind = kDirectLoad32bpb;
      texel_size = 4;
      break;
    case kLoadShaderIndex64bpb:
      kind = kDirectLoad64bpb;
      texel_size = 8;
      break;
    default:
      return -1;
  }
  // Every view format of the image must be of the view format's size, or the
  // bits wouldn't map one to one.
  auto host_texel_size = [](VkFormat format) -> uint32_t {
    switch (format) {
      case VK_FORMAT_R8G8B8A8_UNORM:
      case VK_FORMAT_R8G8B8A8_SNORM:
      case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      case VK_FORMAT_R16G16_UNORM:
      case VK_FORMAT_R16G16_SNORM:
      case VK_FORMAT_R16G16_SFLOAT:
      case VK_FORMAT_R32_SFLOAT:
        return 4;
      case VK_FORMAT_R16G16B16A16_UNORM:
      case VK_FORMAT_R16G16B16A16_SNORM:
      case VK_FORMAT_R16G16B16A16_SFLOAT:
      case VK_FORMAT_R32G32_SFLOAT:
        return 8;
      default:
        return 0;
    }
  };
  VkFormat image_formats[2];
  GetTextureImageFormats(key, image_formats);
  if (image_formats[0] == VK_FORMAT_UNDEFINED ||
      host_texel_size(image_formats[0]) != texel_size ||
      (image_formats[1] != VK_FORMAT_UNDEFINED &&
       host_texel_size(image_formats[1]) != texel_size) ||
      !IsDirectLoadImageSupported(image_formats[0])) {
    return -1;
  }
  return kind;
}

bool VulkanTextureCache::IsDirectLoadImageSupported(VkFormat format) {
  auto it = direct_load_image_support_.find(format);
  if (it != direct_load_image_support_.end()) {
    return it->second;
  }
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  VkImageFormatProperties image_format_properties;
  bool supported =
      vulkan_device->vulkan_instance()->functions().vkGetPhysicalDeviceImageFormatProperties(
          vulkan_device->physical_device(), format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
              VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
          VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT,
          &image_format_properties) == VK_SUCCESS;
  if (!supported) {
    REXGPU_INFO("vulkan_texture_load_direct: format {} can't have the storage usage, loaded "
                "through the scratch buffer",
                uint32_t(format));
  }
  direct_load_image_support_.emplace(format, supported);
  return supported;
}

bool VulkanTextureCache::EnsureDirectLoadBindings(VulkanTexture& texture, DirectLoadKind kind) {
  if (texture.direct_load_descriptor_set() != VK_NULL_HANDLE) {
    return true;
  }
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // Only the storage usage for the view: the image's other usages may not be
  // supported by the unsigned integer format.
  VkImageViewUsageCreateInfo view_usage_create_info = {};
  view_usage_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
  view_usage_create_info.usage = VK_IMAGE_USAGE_STORAGE_BIT;
  VkImageViewCreateInfo view_create_info = {};
  view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_create_info.pNext = &view_usage_create_info;
  view_create_info.image = texture.image();
  view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_create_info.format = kDirectLoadViewFormats[kind];
  view_create_info.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                 VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
  view_create_info.subresourceRange =
      ui::vulkan::util::InitializeSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1);
  VkImageView view;
  if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &view) != VK_SUCCESS) {
    REXGPU_ERROR("vulkan_texture_load_direct: failed to create a storage view of a texture");
    return false;
  }

  VkDescriptorSetAllocateInfo set_allocate_info = {};
  set_allocate_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  set_allocate_info.descriptorSetCount = 1;
  set_allocate_info.pSetLayouts = &direct_load_descriptor_set_layout_;
  VkDescriptorPool pool = VK_NULL_HANDLE;
  VkDescriptorSet set = VK_NULL_HANDLE;
  // Sets of destroyed textures go back to their pools, so every pool is tried
  // before a new one is made.
  for (VkDescriptorPool existing_pool : direct_load_descriptor_pools_) {
    set_allocate_info.descriptorPool = existing_pool;
    if (dfn.vkAllocateDescriptorSets(device, &set_allocate_info, &set) == VK_SUCCESS) {
      pool = existing_pool;
      break;
    }
  }
  if (pool == VK_NULL_HANDLE) {
    constexpr uint32_t kSetsPerPool = 256;
    VkDescriptorPoolSize pool_size;
    pool_size.type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    pool_size.descriptorCount = kSetsPerPool;
    VkDescriptorPoolCreateInfo pool_create_info = {};
    pool_create_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_create_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pool_create_info.maxSets = kSetsPerPool;
    pool_create_info.poolSizeCount = 1;
    pool_create_info.pPoolSizes = &pool_size;
    VkDescriptorPool new_pool;
    if (dfn.vkCreateDescriptorPool(device, &pool_create_info, nullptr, &new_pool) == VK_SUCCESS) {
      direct_load_descriptor_pools_.push_back(new_pool);
      set_allocate_info.descriptorPool = new_pool;
      if (dfn.vkAllocateDescriptorSets(device, &set_allocate_info, &set) == VK_SUCCESS) {
        pool = new_pool;
      }
    }
  }
  if (pool == VK_NULL_HANDLE) {
    REXGPU_ERROR("vulkan_texture_load_direct: failed to allocate a storage image descriptor");
    dfn.vkDestroyImageView(device, view, nullptr);
    return false;
  }

  // The image is in the general layout while the load shader writes it.
  VkDescriptorImageInfo image_info;
  image_info.sampler = VK_NULL_HANDLE;
  image_info.imageView = view;
  image_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkWriteDescriptorSet write = {};
  write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  write.dstSet = set;
  write.dstBinding = 0;
  write.dstArrayElement = 0;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  write.pImageInfo = &image_info;
  dfn.vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);

  texture.SetDirectLoadBindings(view, pool, set);
  return true;
}

bool VulkanTextureCache::LoadTextureDataDirect(VulkanTexture& texture, DirectLoadKind kind,
                                               const LoadShaderInfo& load_shader_info) {
  VkPipeline pipeline = direct_load_pipelines_[kind];
  if (pipeline == VK_NULL_HANDLE || !EnsureDirectLoadBindings(texture, kind)) {
    return false;
  }
  TextureKey texture_key = texture.key();
  assert_true(texture_key.scaled_resolve);
  const texture_util::TextureGuestLayout& guest_layout = texture.guest_layout();
  const uint32_t scale_x = draw_resolution_scale_x();
  const uint32_t scale_y = draw_resolution_scale_y();

  // The source: the base's range of the scaled resolve buffer, as for a load
  // through the scratch buffer.
  uint32_t source_start_unscaled = texture_key.base_page << 12;
  uint32_t guest_size = texture.GetGuestBaseSize();
  if (!EnsureScaledResolveMemoryCommitted(source_start_unscaled, guest_size) ||
      !MakeScaledResolveRangeCurrent(source_start_unscaled, guest_size)) {
    return false;
  }
  VkBuffer scaled_buffer = GetCurrentScaledResolveBuffer();
  if (scaled_buffer == VK_NULL_HANDLE) {
    return false;
  }
  VkDescriptorSet descriptor_set_source = command_processor_.AllocateSingleTransientDescriptor(
      VulkanCommandProcessor::SingleTransientDescriptorLayout::kStorageBufferCompute);
  if (descriptor_set_source == VK_NULL_HANDLE) {
    return false;
  }
  const uint32_t scale_area = scale_x * scale_y;
  VkDescriptorBufferInfo source_buffer_info;
  source_buffer_info.buffer = scaled_buffer;
  source_buffer_info.offset =
      uint64_t(source_start_unscaled) * scale_area - GetCurrentScaledResolveBufferBaseOffset();
  // Shaders read up to 16 bytes at once.
  source_buffer_info.range = rex::align(uint64_t(guest_size) * scale_area, uint64_t(16));
  VkWriteDescriptorSet source_write = {};
  source_write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  source_write.dstSet = descriptor_set_source;
  source_write.dstBinding = 0;
  source_write.dstArrayElement = 0;
  source_write.descriptorCount = 1;
  source_write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  source_write.pBufferInfo = &source_buffer_info;
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  vulkan_device->functions().vkUpdateDescriptorSets(vulkan_device->device(), 1, &source_write, 0,
                                                    nullptr);

  // Nothing can fail from here on. The whole level is written, so a texture
  // never loaded before starts from the undefined layout. The scaled resolve
  // buffers are made visible to compute shader reads by the barrier after
  // each resolve.
  TransitionTextureUsage(texture, VulkanTexture::Usage::kComputeWrite);

  DeferredCommandBuffer& command_buffer = command_processor_.deferred_command_buffer();
  command_processor_.BindExternalComputePipeline(pipeline);
  VkDescriptorSet descriptor_set_dest = texture.direct_load_descriptor_set();
  command_buffer.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE,
                                         direct_load_pipeline_layout_,
                                         kLoadDescriptorSetIndexDestination, 1,
                                         &descriptor_set_dest, 0, nullptr);
  command_buffer.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE,
                                         direct_load_pipeline_layout_,
                                         kLoadDescriptorSetIndexSource, 1, &descriptor_set_source,
                                         0, nullptr);

  // As the load through the scratch buffer sets them for the base, without
  // the host layout, which the direct shader doesn't use.
  const FormatInfo* guest_format_info = FormatInfo::Get(texture_key.format);
  const uint32_t width = texture_key.GetWidth();
  const uint32_t height = texture_key.GetHeight();
  LoadConstants load_constants = {};
  load_constants.is_tiled_3d_endian_scale =
      uint32_t(texture_key.tiled) | (uint32_t(texture.force_load_3d_tiling()) << 1) |
      (uint32_t(texture_key.endianness) << 2) | (scale_x << 4) | (scale_y << 7);
  load_constants.guest_offset = 0;
  load_constants.guest_pitch_aligned =
      guest_layout.base.row_pitch_bytes / guest_format_info->bytes_per_block();
  load_constants.guest_z_stride_block_rows_aligned = guest_layout.base.z_slice_stride_block_rows;
  // 1x1 blocks (GetDirectLoadKind): the image's size.
  load_constants.size_blocks[0] = width * scale_x;
  load_constants.size_blocks[1] = height * scale_y;
  load_constants.size_blocks[2] = 1;
  load_constants.host_offset = 0;
  load_constants.host_pitch = 0;
  load_constants.height_texels = height;
  command_buffer.CmdVkPushConstants(direct_load_pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                    sizeof(load_constants), &load_constants);

  // The same blocks per thread as the 32bpb and 64bpb load shaders.
  uint32_t guest_x_blocks_per_group_log2 = load_shader_info.GetGuestXBlocksPerGroupLog2();
  uint32_t group_count_x =
      (load_constants.size_blocks[0] + ((UINT32_C(1) << guest_x_blocks_per_group_log2) - 1)) >>
      guest_x_blocks_per_group_log2;
  uint32_t group_count_y =
      (load_constants.size_blocks[1] + ((UINT32_C(1) << kLoadGuestYBlocksPerGroupLog2) - 1)) >>
      kLoadGuestYBlocksPerGroupLog2;
  command_processor_.SubmitBarriers(true);
  command_buffer.CmdVkDispatch(group_count_x, group_count_y, 1);
  return true;
}

bool VulkanTextureCache::ReadBackDirectLoadVerification(VulkanTexture& texture,
                                                        uint32_t bytes_per_texel,
                                                        uint32_t index) {
  TextureKey texture_key = texture.key();
  const uint32_t width = texture_key.GetWidth() * draw_resolution_scale_x();
  const uint32_t height = texture_key.GetHeight() * draw_resolution_scale_y();
  DirectLoadVerification& verification = direct_load_verification_pending_;
  assert_true(verification.buffers[index] == VK_NULL_HANDLE);

  VkBufferCreateInfo buffer_create_info = {};
  buffer_create_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_create_info.size = VkDeviceSize(width) * height * bytes_per_texel;
  buffer_create_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  buffer_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  VmaAllocationCreateInfo allocation_create_info = {};
  allocation_create_info.flags =
      VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
  allocation_create_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
  if (vmaCreateBuffer(vma_allocator_, &buffer_create_info, &allocation_create_info,
                      &verification.buffers[index], &verification.allocations[index],
                      nullptr) != VK_SUCCESS) {
    verification.buffers[index] = VK_NULL_HANDLE;
    REXGPU_ERROR("vulkan_texture_load_direct_verify: failed to create a readback buffer");
    return false;
  }
  verification.key = texture_key;
  verification.width = width;
  verification.height = height;
  verification.bytes_per_texel = bytes_per_texel;

  TransitionTextureUsage(texture, VulkanTexture::Usage::kTransferSource);
  command_processor_.SubmitBarriers(true);
  VkBufferImageCopy* region =
      command_processor_.deferred_command_buffer().CmdCopyImageToBufferEmplace(
          texture.image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, verification.buffers[index], 1);
  region->bufferOffset = 0;
  // Rows of texels without padding.
  region->bufferRowLength = 0;
  region->bufferImageHeight = 0;
  region->imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  region->imageSubresource.mipLevel = 0;
  region->imageSubresource.baseArrayLayer = 0;
  region->imageSubresource.layerCount = 1;
  region->imageOffset = {0, 0, 0};
  region->imageExtent = {width, height, 1};
  // Read by the host once the submission is done (CompletedSubmissionUpdated).
  command_processor_.PushBufferMemoryBarrier(
      verification.buffers[index], 0, VK_WHOLE_SIZE, VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
  command_processor_.SubmitBarriers(true);
  return true;
}

void VulkanTextureCache::CompareDirectLoadVerification(uint64_t completed_submission_index) {
  auto it = direct_load_verifications_.begin();
  while (it != direct_load_verifications_.end()) {
    if (it->submission_index > completed_submission_index) {
      ++it;
      continue;
    }
    if (it->buffers[0] != VK_NULL_HANDLE && it->buffers[1] != VK_NULL_HANDLE) {
      const uint8_t* data[2];
      for (size_t i = 0; i < 2; ++i) {
        vmaInvalidateAllocation(vma_allocator_, it->allocations[i], 0, VK_WHOLE_SIZE);
        VmaAllocationInfo allocation_info;
        vmaGetAllocationInfo(vma_allocator_, it->allocations[i], &allocation_info);
        data[i] = static_cast<const uint8_t*>(allocation_info.pMappedData);
      }
      if (data[0] && data[1]) {
        const uint32_t texel_count = it->width * it->height;
        const uint32_t bpt = it->bytes_per_texel;
        uint32_t differing = 0;
        uint32_t first_differing = 0;
        for (uint32_t i = 0; i < texel_count; ++i) {
          if (std::memcmp(data[0] + size_t(i) * bpt, data[1] + size_t(i) * bpt, bpt)) {
            if (!differing) {
              first_differing = i;
            }
            ++differing;
          }
        }
        ++direct_load_verified_count_;
        if (differing) {
          ++direct_load_mismatch_count_;
          if (direct_load_mismatch_count_ <= 32) {
            uint64_t texels[2] = {};
            for (size_t i = 0; i < 2; ++i) {
              std::memcpy(&texels[i], data[i] + size_t(first_differing) * bpt, bpt);
            }
            REXGPU_WARN(
                "vulkan_texture_load_direct_verify: {} {}x{} at 0x{:08X}: {} of {} texels "
                "differ, the first at ({}, {}): 0x{:X} through the scratch buffer, 0x{:X} "
                "directly",
                FormatInfo::Get(it->key.format)->name, it->width, it->height,
                it->key.base_page << 12, differing, texel_count, first_differing % it->width,
                first_differing / it->width, texels[0], texels[1]);
          }
        }
        if (direct_load_verified_count_ % 100 == 1) {
          REXGPU_INFO("vulkan_texture_load_direct_verify: {} loads compared, {} differ",
                      direct_load_verified_count_, direct_load_mismatch_count_);
        }
      }
    }
    for (size_t i = 0; i < it->buffers.size(); ++i) {
      if (it->buffers[i] != VK_NULL_HANDLE) {
        vmaDestroyBuffer(vma_allocator_, it->buffers[i], it->allocations[i]);
      }
    }
    it = direct_load_verifications_.erase(it);
  }
}

xenos::ClampMode VulkanTextureCache::NormalizeClampMode(xenos::ClampMode clamp_mode) const {
  if (clamp_mode == xenos::ClampMode::kClampToHalfway) {
    // No GL_CLAMP (clamp to half edge, half border) equivalent in Vulkan, but
    // there's no Direct3D 9 equivalent anyway, and too weird to be suitable for
    // intentional real usage.
    return xenos::ClampMode::kClampToEdge;
  }
  if (clamp_mode == xenos::ClampMode::kMirrorClampToEdge ||
      clamp_mode == xenos::ClampMode::kMirrorClampToHalfway ||
      clamp_mode == xenos::ClampMode::kMirrorClampToBorder) {
    // No equivalents for anything other than kMirrorClampToEdge in Vulkan.
    return command_processor_.GetVulkanDevice()->properties().samplerMirrorClampToEdge
               ? xenos::ClampMode::kMirrorClampToEdge
               : xenos::ClampMode::kMirroredRepeat;
  }
  return clamp_mode;
}

}  // namespace rex::graphics::vulkan
