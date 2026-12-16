/**
 * @file        graphics/native/resolve_memory.cpp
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

#include <rex/graphics/native/resolve_memory.h>

#include <algorithm>
#include <cstring>
#include <string>

#include <rex/cvar.h>
#include <rex/graphics/native/edram_tiles.h>
#include <rex/graphics/native/render_targets.h>
#include <rex/graphics/native/shared_memory.h>
#include <rex/graphics/native/submission.h>
#include <rex/graphics/register_file.h>
#include <rex/graphics/vulkan/glsl_compile.h>
#include <rex/graphics/xenos.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/ui/vulkan/util.h>

REXCVAR_DEFINE_BOOL(native_resolve_dump_samples, true, "GPU",
                    "Native renderer: a resolve's dump of the render target into the EDRAM "
                    "buffer writes only the samples its copy reads (its sample selection: one "
                    "sample of a multisampled surface, or the pair it averages); off: all "
                    "samples, as before")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(native_resolve_direct, true, "GPU",
                    "Native renderer: a resolve copied bit for bit (32bpp colour into a format "
                    "taking it as it is, one sample; depth) from a render target that is the "
                    "resolve's surface (base, pitch, MSAA, format) is written into memory "
                    "straight from the render target, without its dump into the EDRAM buffer "
                    "first (COGBox direct raw resolve); off: dump, then the SDK's copy shader")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(native_resolve_direct_converting, true, "GPU",
                    "With native_resolve_memory_lazy: write supported single-sample 1x colour "
                    "resolves to RGBA16F guest memory directly from the render target")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(native_resolve_vector_rgba16f, true, "GPU",
                    "Use format-specific RGBA16F resolve writers with one 8-byte storage "
                    "buffer store per pixel on Intel integrated GPUs.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(native_resolve_uniform_stencil, true, "GPU",
                    "Keep only the stencil byte when every tile in a deferred depth resolve "
                    "is known to have the same stencil value.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(native_resolve_stencil_byte_store, true, "GPU",
                    "Write one byte per invocation when taking deferred depth stencil snapshots "
                    "on Intel integrated GPUs with uniformAndStorageBuffer8BitAccess.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace rex::graphics::native {

// The SDK's resolve copy shaders (`xb buildshaders`), unscaled.
namespace shaders {
#include "../shaders/vulkan_spirv/resolve_dxt3aas1111_cs.h"
#include "../shaders/vulkan_spirv/resolve_fast_32bpp_1x2xmsaa_cs.h"
#include "../shaders/vulkan_spirv/resolve_fast_32bpp_4xmsaa_cs.h"
#include "../shaders/vulkan_spirv/resolve_fast_64bpp_1x2xmsaa_cs.h"
#include "../shaders/vulkan_spirv/resolve_fast_64bpp_4xmsaa_cs.h"
#include "../shaders/vulkan_spirv/resolve_full_128bpp_cs.h"
#include "../shaders/vulkan_spirv/resolve_full_16bpp_cs.h"
#include "../shaders/vulkan_spirv/resolve_full_32bpp_cs.h"
#include "../shaders/vulkan_spirv/resolve_full_64bpp_cs.h"
#include "../shaders/vulkan_spirv/resolve_full_8bpp_cs.h"
}  // namespace shaders

namespace util = ui::vulkan::util;

namespace {

enum LogReason : uint32_t {
  kLogSetup = 1u << 0,
  kLogDescriptors = 1u << 1,
  kLogShader = 1u << 2,
  kLogDestMemory = 1u << 3,
  kLogDirect = 1u << 4,
  kLogDirectConverting = 1u << 5,
  kLogUniformStencil = 1u << 6,
  kLogStencilByteStore = 1u << 7,
  kLogVectorRgba16f = 1u << 8,
};

struct CopyShaderCode {
  const uint32_t* code;
  size_t size;
};
// By draw_util::ResolveCopyShaderIndex.
const CopyShaderCode kCopyShaders[size_t(draw_util::ResolveCopyShaderIndex::kCount)] = {
    {shaders::resolve_fast_32bpp_1x2xmsaa_cs, sizeof(shaders::resolve_fast_32bpp_1x2xmsaa_cs)},
    {shaders::resolve_fast_32bpp_4xmsaa_cs, sizeof(shaders::resolve_fast_32bpp_4xmsaa_cs)},
    {shaders::resolve_fast_64bpp_1x2xmsaa_cs, sizeof(shaders::resolve_fast_64bpp_1x2xmsaa_cs)},
    {shaders::resolve_fast_64bpp_4xmsaa_cs, sizeof(shaders::resolve_fast_64bpp_4xmsaa_cs)},
    {shaders::resolve_full_8bpp_cs, sizeof(shaders::resolve_full_8bpp_cs)},
    {shaders::resolve_full_16bpp_cs, sizeof(shaders::resolve_full_16bpp_cs)},
    {shaders::resolve_full_32bpp_cs, sizeof(shaders::resolve_full_32bpp_cs)},
    {shaders::resolve_full_64bpp_cs, sizeof(shaders::resolve_full_64bpp_cs)},
    {shaders::resolve_full_128bpp_cs, sizeof(shaders::resolve_full_128bpp_cs)},
    {shaders::resolve_dxt3aas1111_cs, sizeof(shaders::resolve_dxt3aas1111_cs)},
};

constexpr VkDeviceSize kEdramBufferSize =
    VkDeviceSize(xenos::kEdramTileCount) * xenos::kEdramTileWidthSamples *
    xenos::kEdramTileHeightSamples * sizeof(uint32_t);

constexpr uint32_t kSetsPerPool = 64;
constexpr uint32_t kTransientSets = 256;

// After "#version 460", the samplerless texture extension and SRC_DEPTH /
// SRC_MS (0 or 1): one invocation per sample of the resolve's EDRAM tiles, in
// the EDRAM's order (neighbouring invocations write neighbouring cells, as the
// SDK's DumpRenderTargets does), into the EDRAM buffer as XeEdramOffsetBytes
// lays it out (at scale 1), in the raw cells the resolve shaders unpack. Each
// cell is read from the dumped target where it holds that tile (its own base
// and pitch: the target can be another one than the resolve's, with its own
// MSAA), from the guest pixel and sample the cell is (XeEdramOffsetBytes
// backwards); cells the resolve's copy doesn't read (its sample selection, in
// the resolve's MSAA) are skipped. At a resolution scale, from the host pixel
// holding the guest pixel's centre (CenterPixel, the SDK's readback downscale
// picks one sample too).
constexpr char kDumpShaderHead[] = R"glsl(
layout(local_size_x = 16, local_size_y = 4, local_size_z = 1) in;

layout(push_constant) uniform Constants {
  // The resolve's tiles: span_base + row * span_pitch + column, for
  // span_rows rows of span_columns.
  uint span_base;
  uint span_pitch;
  uint span_columns;
  uint span_rows;
  // The dumped target.
  uint base_tiles;
  uint pitch_tiles;
  // xenos::MsaaSamples.
  uint msaa_samples;
  // Key xenos::ColorRenderTargetFormat, or DepthRenderTargetFormat.
  uint format;
  // 1 for 64bpp.
  uint format_ints_log2;
  // Its guest pixels.
  uint surface_width;
  uint surface_height;
  uint tile_count;
  // The resolve's xenos::MsaaSamples, and a bit per sample its copy reads.
  uint view_msaa_samples;
  uint sample_mask;
  // The target's scale in quarters, and its host size (the last pixel).
  uint scale4;
  uint host_max_x;
  uint host_max_y;
} c;

)glsl";

// The source target's bindings (set 0), and its raw EDRAM cells from its host
// values (the push constants' `format`): shared by the dump and the direct
// resolve (native_resolve_direct).
constexpr char kSourceShaderPart[] = R"glsl(
#if SRC_MS
#define SOURCE_TEXTURE texture2DMS
#define SOURCE_UTEXTURE utexture2DMS
#define FETCH(t, p, s) texelFetch(t, p, int(s))
#else
#define SOURCE_TEXTURE texture2D
#define SOURCE_UTEXTURE utexture2D
#define FETCH(t, p, s) texelFetch(t, p, 0)
#endif

#if SRC_DEPTH
layout(set = 0, binding = 0) uniform SOURCE_TEXTURE src_depth;
layout(set = 0, binding = 1) uniform SOURCE_UTEXTURE src_stencil;
#else
layout(set = 0, binding = 0) uniform SOURCE_TEXTURE src_color;
#endif

uint Encode7e3(float f) {
  uint b = floatBitsToUint(clamp(f, 0.0, 31.875));
  uint biased = b < 0x3E800000u
                    ? ((b & 0x7FFFFFu) | 0x800000u) >> min(125u - (b >> 23), 24u)
                    : b + 0xC2000000u;
  return ((biased + 0x7FFFu + ((biased >> 16) & 1u)) >> 16) & 0x3FFu;
}

uint Encode20e4(float f) {
  uint b = floatBitsToUint(clamp(f, 0.0, 1.99999988));
  uint biased = b < 0x38800000u
                    ? ((b & 0x7FFFFFu) | 0x800000u) >> min(113u - (b >> 23), 24u)
                    : b + 0xC8000000u;
  return ((biased + 3u + ((biased >> 3) & 1u)) >> 3) & 0xFFFFFFu;
}

// 16-bit fixed surfaces hold value / 32 on the host: the EDRAM's int16 is
// value * 1024 (XeUnpackR16G16Edram), the host's snorm * 32767.
uint PackFixed16(vec2 v) {
  uvec2 s = uvec2(ivec2(round(clamp(v, -1.0, 1.0) * 32767.0))) & 0xFFFFu;
  return s.x | (s.y << 16);
}

uint PackColor32(vec4 color) {
  switch (c.format) {
    case 2u:
    case 10u: {
      uvec3 rgb = uvec3(round(clamp(color.rgb, 0.0, 1.0) * 1023.0));
      return rgb.r | (rgb.g << 10) | (rgb.b << 20) |
             (uint(round(clamp(color.a, 0.0, 1.0) * 3.0)) << 30);
    }
    case 3u:
    case 12u:
      return Encode7e3(color.r) | (Encode7e3(color.g) << 10) | (Encode7e3(color.b) << 20) |
             (uint(round(clamp(color.a, 0.0, 1.0) * 3.0)) << 30);
    case 4u:
      return PackFixed16(color.rg);
    case 6u:
      return packHalf2x16(color.rg);
    case 14u:
      return floatBitsToUint(color.r);
    default: {
      // k_8_8_8_8 (and its gamma variant's raw bytes).
      uvec4 b = uvec4(round(clamp(color, 0.0, 1.0) * 255.0));
      return b.r | (b.g << 8) | (b.b << 16) | (b.a << 24);
    }
  }
}

uvec2 PackColor64(vec4 color) {
  switch (c.format) {
    case 5u:  // k_16_16_16_16
      return uvec2(PackFixed16(color.rg), PackFixed16(color.ba));
    case 7u:  // k_16_16_16_16_FLOAT
      return uvec2(packHalf2x16(color.rg), packHalf2x16(color.ba));
    default:  // k_32_32_FLOAT
      return uvec2(floatBitsToUint(color.r), floatBitsToUint(color.g));
  }
}

)glsl";

constexpr char kDumpShaderMain[] = R"glsl(
layout(set = 1, binding = 0, std430) buffer Edram {
  uint edram[];
};

void main() {
  // The cell: a tile of the span, and its sample column and row there (80x16
  // samples, 40x16 for 64bpp).
  uvec2 index = gl_GlobalInvocationID.xy;
  uint tile_width = 80u >> c.format_ints_log2;
  uint span_column = index.x / tile_width;
  uint span_row = index.y >> 4u;
  if (span_column >= c.span_columns || span_row >= c.span_rows) {
    return;
  }
  uvec2 cell = uvec2(index.x - span_column * tile_width, index.y & 15u);
  // The resolve's sample index of the cell (bit 1 of the sample column and row
  // within the tile, which a depth tile's swapped halves keep: 40 is a
  // multiple of 4).
  uint view_sample = c.view_msaa_samples >= 2u ? (((cell.x >> 1u) & 1u) | (cell.y & 2u))
                     : c.view_msaa_samples == 1u ? ((cell.x >> 1u) & 1u)
                                                 : 0u;
  if (((c.sample_mask >> view_sample) & 1u) == 0u) {
    return;
  }
  uint tile = (c.span_base + span_row * c.span_pitch + span_column) % c.tile_count;
  // The tile's row and column in the target.
  uint relative = (tile + c.tile_count - c.base_tiles % c.tile_count) % c.tile_count;
  uint target_row = relative / c.pitch_tiles;
  uint target_column = relative - target_row * c.pitch_tiles;
  // The target's sample there (depth tiles have their halves swapped).
  uvec2 guest_sample = cell;
#if SRC_DEPTH
  uint tile_width_half = tile_width >> 1u;
  guest_sample.x = guest_sample.x >= tile_width_half ? guest_sample.x - tile_width_half
                                                     : guest_sample.x + tile_width_half;
#endif
  guest_sample += uvec2(target_column * tile_width, target_row * 16u);
  // Its pixel and sample index (XeEdramOffsetBytes' mapping backwards).
  uvec2 pixel;
  uint pixel_sample_index;
  if (c.msaa_samples >= 2u) {
    pixel = ((guest_sample >> 2u) << 1u) | (guest_sample & 1u);
    pixel_sample_index = ((guest_sample.x >> 1u) & 1u) | (guest_sample.y & 2u);
  } else if (c.msaa_samples == 1u) {
    pixel.x = (guest_sample.x & ~2u) | (guest_sample.y & 2u);
    pixel.y = ((guest_sample.y >> 2u) << 1u) | (guest_sample.y & 1u);
    pixel_sample_index = (guest_sample.x >> 1u) & 1u;
  } else {
    pixel = guest_sample;
    pixel_sample_index = 0u;
  }
  if (pixel.x >= c.surface_width || pixel.y >= c.surface_height) {
    return;
  }
  ivec2 coord = ivec2(min(((pixel * 2u + 1u) * c.scale4 - 1u) >> 3u,
                          uvec2(c.host_max_x, c.host_max_y)));
  // The host sample of guest sample s: 2x has the top one (guest 0) at host
  // sample 1 with the standard locations, as the EDRAM transfers read it.
  uint host_s = c.msaa_samples == 1u ? pixel_sample_index ^ 1u : pixel_sample_index;
  uint offset = tile * (80u * 16u) + ((cell.y * tile_width + cell.x) << c.format_ints_log2);
#if SRC_DEPTH
  // Float24 depth is held at half its value on the host (the draws'
  // viewport, GetHostViewportInfo full_float24_in_0_to_1).
  float depth = FETCH(src_depth, coord, host_s).r;
  uint depth24 =
      c.format == 1u ? Encode20e4(depth * 2.0) : uint(round(clamp(depth, 0.0, 1.0) * 16777215.0));
  edram[offset] = (depth24 << 8) | (FETCH(src_stencil, coord, host_s).r & 0xFFu);
#else
  vec4 color = FETCH(src_color, coord, host_s);
  if (c.format_ints_log2 != 0u) {
    uvec2 cells = PackColor64(color);
    edram[offset] = cells.x;
    edram[offset + 1u] = cells.y;
  } else {
    edram[offset] = PackColor32(color);
  }
#endif
}
)glsl";

// The dump's local size.
constexpr uint32_t kDumpGroupWidth = 16;
constexpr uint32_t kDumpGroupHeight = 4;

struct DumpConstants {
  uint32_t span_base;
  uint32_t span_pitch;
  uint32_t span_columns;
  uint32_t span_rows;
  uint32_t base_tiles;
  uint32_t pitch_tiles;
  uint32_t msaa_samples;
  uint32_t format;
  uint32_t format_ints_log2;
  uint32_t surface_width;
  uint32_t surface_height;
  uint32_t tile_count;
  uint32_t view_msaa_samples;
  uint32_t sample_mask;
  uint32_t scale4;
  uint32_t host_max_x;
  uint32_t host_max_y;
};

// native_resolve_direct: the SDK's fast 32bpp copy (resolve_fast_32bpp_*:
// 32bpp colour bit for bit in a format the destination takes as it is, one
// sample; depth) reading the source render target itself instead of the EDRAM
// buffer, when the target is the resolve's surface (its base, pitch, MSAA and
// format): the copy's pixel is the target's pixel, so no dump. After the
// source part. One invocation a pixel, 8x8 pixels a group (as the dump reads
// the target: neighbouring invocations read neighbouring pixels; 8 pixels an
// invocation, as the SDK's shader reads its buffer, read the image 8 pixels
// apart and cost about what the dump saved, UHD 770 2026-12-08), written as
// the SDK's shader writes them: the cell packed as the dump packs it
// (kSourceShaderPart), its red / blue swap, tiled destination address
// (XenosTextureTiledAddress2D / 3D, unscaled) and 32-bit endian swap.
constexpr char kDirectShaderHead[] = R"glsl(
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(push_constant) uniform Constants {
  // The SDK's copy constants (draw_util::ResolveCopyShaderConstants).
  uint edram_info;
  uint coordinate_info;
  uint dest_info;
  uint dest_coordinate_info;
  uint dest_base;
  // The copy's first pixel in the target (guest pixels).
  uint origin_x;
  uint origin_y;
  // Key xenos::ColorRenderTargetFormat, or DepthRenderTargetFormat.
  uint format;
#ifdef DEFERRED_DEPTH_WRITE
  uint uniform_stencil_plus_one;
#else
  // The host sample read (the copy's first sample).
  uint host_sample;
#endif
  // The target's scale in quarters, and its host size (the last pixel).
  uint scale4;
  uint host_max_x;
  uint host_max_y;
} c;
)glsl";

constexpr char kDirectShaderSource[] = R"glsl(
layout(set = 1, binding = 0, std430) buffer Dest {
  uint dest[];
};

uint SourceCell(uvec2 pixel) {
  ivec2 coord = ivec2(min(((pixel * 2u + 1u) * c.scale4 - 1u) >> 3u,
                          uvec2(c.host_max_x, c.host_max_y)));
#if SRC_DEPTH
  float depth = FETCH(src_depth, coord, c.host_sample).r;
  uint depth24 =
      c.format == 1u ? Encode20e4(depth * 2.0) : uint(round(clamp(depth, 0.0, 1.0) * 16777215.0));
  return (depth24 << 8) | (FETCH(src_stencil, coord, c.host_sample).r & 0xFFu);
#else
  return PackColor32(FETCH(src_color, coord, c.host_sample));
#endif
}

)glsl";

// The direct shader after its SourceCell: the destination address and the
// store (shared with the deferred depth write).
constexpr char kDirectShaderBody[] = R"glsl(
int TiledAddressCombine(int outer_inner_bytes, int bank, int pipe, int y_lsb) {
  return (y_lsb << 4) | (pipe << 6) | (bank << 11) | (outer_inner_bytes & 0xF) |
         (((outer_inner_bytes >> 4) & 0x1) << 5) | (((outer_inner_bytes >> 5) & 0x7) << 8) |
         (outer_inner_bytes >> 8 << 12);
}

// 4 bytes per block.
int TiledAddress2D(ivec2 p, uint pitch_macro_tiles) {
  int outer_blocks = ((p.y >> 5) * int(pitch_macro_tiles) + (p.x >> 5)) << 6;
  int inner_blocks = (((p.y >> 1) & 0x7) << 3) | (p.x & 0x7);
  int outer_inner_bytes = (outer_blocks | inner_blocks) << 2;
  int bank = (p.y >> 4) & 0x1;
  int pipe = ((p.x >> 3) & 0x3) ^ (((p.y >> 3) & 0x1) << 1);
  return TiledAddressCombine(outer_inner_bytes, bank, pipe, p.y & 1);
}

int TiledAddress3D(ivec3 p, uint pitch_macro_tiles, uint height_macro_tiles) {
  int outer_blocks = ((((p.z >> 2) * int(height_macro_tiles) + (p.y >> 4)) *
                       int(pitch_macro_tiles)) +
                      (p.x >> 5))
                     << 7;
  int inner_blocks = ((p.z & 0x3) << 5) | (((p.y >> 1) & 0x3) << 3) | (p.x & 0x7);
  int outer_inner_bytes = (outer_blocks | inner_blocks) << 2;
  int bank = ((p.y >> 3) ^ (p.z >> 2)) & 0x1;
  int pipe = ((p.x >> 3) & 0x3) ^ (bank << 1);
  return TiledAddressCombine(outer_inner_bytes, bank, pipe, p.y & 1);
}

uint EndianSwap32(uint value, uint endian) {
  // kXenosEndian_8in16 1, 8in32 2, 16in32 3.
  if (endian == 1u || endian == 2u) {
    value = ((value & 0x00FF00FFu) << 8u) | ((value & 0xFF00FF00u) >> 8u);
  }
  if (endian == 2u || endian == 3u) {
    value = (value << 16u) | (value >> 16u);
  }
  return value;
}

uint SwapRedBlue(uint pixels, uint edram_format) {
  switch (edram_format) {
    case 0u:  // 8_8_8_8
    case 1u:  // 8_8_8_8_GAMMA
      return (pixels & ~0xFF00FFu) | ((pixels & 0xFFu) << 16u) | ((pixels >> 16u) & 0xFFu);
    case 2u:   // 2_10_10_10
    case 3u:   // 2_10_10_10_FLOAT
    case 10u:  // 2_10_10_10_AS_10_10_10_10
    case 12u:  // 2_10_10_10_FLOAT_AS_16_16_16_16
      return (pixels & ~0x3FF003FFu) | ((pixels & 0x3FFu) << 20u) | ((pixels >> 20u) & 0x3FFu);
    default:
      return pixels;
  }
}

void main() {
  uint width = ((c.coordinate_info >> 5u) & ((1u << 11u) - 1u)) << 3u;
  uvec2 pixel_index = gl_GlobalInvocationID.xy;
  if (pixel_index.x >= width) {
    return;
  }
#ifdef DEFERRED_DEPTH_WRITE
  pixel_index.y += c.origin_y;
  uint cell = SourceCell(pixel_index);
#else
  uint cell = SourceCell(uvec2(c.origin_x, c.origin_y) + pixel_index);
#endif
  if ((c.dest_info & (1u << 24u)) != 0u) {
    cell = SwapRedBlue(cell, (c.edram_info >> 26u) & 15u);
  }
  // XeResolveDestPixelAddress, unscaled.
  uvec2 dest_position =
      pixel_index + (((uvec2(c.dest_coordinate_info) >> uvec2(20u, 24u)) & 15u) << 3u);
  uint pitch_macro_tiles = c.dest_coordinate_info & ((1u << 10u) - 1u);
  uint dest_address;
  if ((c.dest_info & (1u << 3u)) != 0u) {
    uint slice = (c.dest_info >> 4u) & 7u;
    uint height_macro_tiles = ((c.dest_coordinate_info >> 10u) & ((1u << 10u) - 1u)) << 1u;
    dest_address = uint(TiledAddress3D(ivec3(uvec3(dest_position, slice)), pitch_macro_tiles,
                                       height_macro_tiles));
  } else {
    dest_address = uint(TiledAddress2D(ivec2(dest_position), pitch_macro_tiles));
  }
  dest_address += c.dest_base;
  dest[dest_address >> 2u] = EndianSwap32(cell, c.dest_info & 7u);
}
)glsl";

struct DirectConstants {
  uint32_t edram_info;
  uint32_t coordinate_info;
  uint32_t dest_info;
  uint32_t dest_coordinate_info;
  uint32_t dest_base;
  uint32_t origin_x;
  uint32_t origin_y;
  uint32_t format;
  uint32_t host_sample;
  uint32_t scale4;
  uint32_t host_max_x;
  uint32_t host_max_y;
};

// The samples (a bit per sample index, in the resolve's MSAA) the SDK's copy
// shaders read for a sanitized sample selection: the first one, and with
// averaging the others of the pair or the four (XeResolveFirstSampleIndex,
// XeResolveColorCopySampleOffsetsBytes).
// native_resolve_memory_lazy, depth: the target's stencil over the copy
// (one sample, from its (0, 0)) kept in a buffer, one byte per pixel in row
// order (the texture keeps the depth). The direct
// layout: set 0 the target (its stencil view at binding 1), set 1 the buffer.
constexpr char kStencilSnapshotShader[] = R"glsl(
#extension GL_EXT_samplerless_texture_functions : require
#ifdef STENCIL_BYTE_STORE
#extension GL_EXT_shader_8bit_storage : require
layout(local_size_x = 16, local_size_y = 4, local_size_z = 1) in;
#else
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
#endif

layout(push_constant) uniform Constants {
  uint width;
  uint height;
} c;

layout(set = 0, binding = 1) uniform utexture2D src_stencil;
layout(set = 1, binding = 0, std430) writeonly buffer Stencil {
#ifdef STENCIL_BYTE_STORE
  uint8_t stencil[];
#else
  uint stencil[];
#endif
};

void main() {
  uvec2 index = gl_GlobalInvocationID.xy;
#ifdef STENCIL_BYTE_STORE
  if (index.x < c.width && index.y < c.height) {
    stencil[index.y * c.width + index.x] = uint8_t(texelFetch(src_stencil, ivec2(index), 0).r);
  }
#else
  uint x = index.x << 2u;
  if (x >= c.width || index.y >= c.height) {
    return;
  }
  uint word = 0u;
  for (uint i = 0u; i < 4u; ++i) {
    word |= (texelFetch(src_stencil, ivec2(x + i, index.y), 0).r & 0xFFu) << (i * 8u);
  }
  stencil[(index.y * c.width + x) >> 2u] = word;
#endif
}
)glsl";

// native_resolve_memory_lazy, depth: the cell the direct shader writes, made
// from the texture the resolve pass drew the depth into (as the texture cache
// holds k_24_8 / k_24_8_FLOAT: float24 already at twice the host's value) and
// the stencil snapshot, from (0, 0) at 1x. Set 0 the texture and the
// snapshot, set 1 the shared memory; then kDirectShaderBody.
constexpr char kDepthWriteSource[] = R"glsl(
layout(set = 0, binding = 0) uniform texture2D src_depth;
#ifndef UNIFORM_STENCIL
layout(set = 0, binding = 1, std430) readonly buffer Stencil {
  uint stencil[];
};
#endif
layout(set = 1, binding = 0, std430) buffer Dest {
  uint dest[];
};

uint Encode20e4(float f) {
  uint b = floatBitsToUint(clamp(f, 0.0, 1.99999988));
  uint biased = b < 0x38800000u
                    ? ((b & 0x7FFFFFu) | 0x800000u) >> min(113u - (b >> 23), 24u)
                    : b + 0xC8000000u;
  return ((biased + 3u + ((biased >> 3) & 1u)) >> 3) & 0xFFFFFFu;
}

uint SourceCell(uvec2 pixel) {
  float depth = texelFetch(src_depth, ivec2(pixel), 0).r;
  uint depth24 =
      c.format == 1u ? Encode20e4(depth) : uint(round(clamp(depth, 0.0, 1.0) * 16777215.0));
#ifdef UNIFORM_STENCIL
  return (depth24 << 8) | (c.uniform_stencil_plus_one - 1u);
#else
  // The snapshot's row length is the copy's width.
  uint width = ((c.coordinate_info >> 5u) & ((1u << 11u) - 1u)) << 3u;
  uint index = pixel.y * width + pixel.x;
  return (depth24 << 8) | ((stencil[index >> 2u] >> ((index & 3u) * 8u)) & 0xFFu);
#endif
}
)glsl";

// native_resolve_memory_lazy, a resolve the SDK's full copy converts (not
// native_resolve_direct's raw cells): its guest memory written later from the
// texture that took the render target's pixels as they are, or directly from
// the target (one sample, with the copy starting at texel (0, 0)). Replicate
// the SDK's full copy: round through the EDRAM cell's precision, red / blue swap,
// the destination format's packing (unsigned or float, no exponent bias),
// tiled 2D address and 32-bit endian swap. A pixel an invocation, 8x8 a group.
// The direct layout: set 0 the image, set 1 the shared memory; the constants
// are DirectConstants' first five words, then the copy's height.
constexpr char kTextureWriteShader[] = R"glsl(
#extension GL_EXT_samplerless_texture_functions : require
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(push_constant) uniform Constants {
  uint edram_info;
  uint coordinate_info;
  uint dest_info;
  uint dest_coordinate_info;
  uint dest_base;
  uint height;
} c;

layout(set = 0, binding = 0) uniform texture2D src_color;
layout(set = 1, binding = 0, std430) buffer Dest {
#ifdef TEXTURE_WRITE_RGBA16F
  uvec2 dest[];
#else
  uint dest[];
#endif
};

uint Encode7e3(float f) {
  uint b = floatBitsToUint(clamp(f, 0.0, 31.875));
  uint biased = b < 0x3E800000u
                    ? ((b & 0x7FFFFFu) | 0x800000u) >> min(125u - (b >> 23), 24u)
                    : b + 0xC2000000u;
  return ((biased + 0x7FFFu + ((biased >> 16) & 1u)) >> 16) & 0x3FFu;
}

// XeUnpackR10G10B10A2Float's component.
float Decode7e3(uint f) {
  if (f == 0u) {
    return 0.0;
  }
  uint mantissa = f & 0x7Fu;
  uint exponent = f >> 7u;
  if (exponent == 0u) {
    uint lzcnt = 7u - uint(findMSB(mantissa));
    exponent = 1u - lzcnt;
    mantissa = (mantissa << lzcnt) & 0x7Fu;
  }
  return uintBitsToFloat(((exponent + 124u) << 23u) | (mantissa << 16u));
}

int TiledAddressCombine(int outer_inner_bytes, int bank, int pipe, int y_lsb) {
  return (y_lsb << 4) | (pipe << 6) | (bank << 11) | (outer_inner_bytes & 0xF) |
         (((outer_inner_bytes >> 4) & 0x1) << 5) | (((outer_inner_bytes >> 5) & 0x7) << 8) |
         (outer_inner_bytes >> 8 << 12);
}

int TiledAddress2D(ivec2 p, uint pitch_macro_tiles, uint bytes_per_block_log2) {
  int outer_blocks = ((p.y >> 5) * int(pitch_macro_tiles) + (p.x >> 5)) << 6;
  int inner_blocks = (((p.y >> 1) & 0x7) << 3) | (p.x & 0x7);
  int outer_inner_bytes = (outer_blocks | inner_blocks) << int(bytes_per_block_log2);
  int bank = (p.y >> 4) & 0x1;
  int pipe = ((p.x >> 3) & 0x3) ^ (((p.y >> 3) & 0x1) << 1);
  return TiledAddressCombine(outer_inner_bytes, bank, pipe, p.y & 1);
}

uint EndianSwap32(uint value, uint endian) {
  if (endian == 1u || endian == 2u) {
    value = ((value & 0x00FF00FFu) << 8u) | ((value & 0xFF00FF00u) >> 8u);
  }
  if (endian == 2u || endian == 3u) {
    value = (value << 16u) | (value >> 16u);
  }
  return value;
}

void main() {
  uint width = ((c.coordinate_info >> 5u) & ((1u << 11u) - 1u)) << 3u;
  uvec2 pixel_index = gl_GlobalInvocationID.xy;
  if (pixel_index.x >= width || pixel_index.y >= c.height) {
    return;
  }
  vec4 color = texelFetch(src_color, ivec2(pixel_index), 0);
  // What the EDRAM cell kept of it.
#if defined(TEXTURE_WRITE_FIXED16)
  color = round(clamp(color, -1.0, 1.0) * 32767.0) * (1.0 / 1024.0);
#elif defined(TEXTURE_WRITE_RGBA16F)
  color = vec4(Decode7e3(Encode7e3(color.r)), Decode7e3(Encode7e3(color.g)),
               Decode7e3(Encode7e3(color.b)), round(clamp(color.a, 0.0, 1.0) * 3.0) / 3.0);
#else
  uint edram_format = (c.edram_info >> 26u) & 15u;
  if (edram_format == 3u || edram_format == 12u) {
    color = vec4(Decode7e3(Encode7e3(color.r)), Decode7e3(Encode7e3(color.g)),
                 Decode7e3(Encode7e3(color.b)), round(clamp(color.a, 0.0, 1.0) * 3.0) / 3.0);
  } else if (edram_format == 5u) {
    // PackFixed16 from the dump, then XeUnpackR16G16B16A16Edram from the copy.
    color = round(clamp(color, -1.0, 1.0) * 32767.0) * (1.0 / 1024.0);
  }
#endif
  if ((c.dest_info & (1u << 24u)) != 0u) {
    color = color.bgra;
  }
#ifdef TEXTURE_WRITE_RGBA16F
  uvec2 words = uvec2(packHalf2x16(color.rg), packHalf2x16(color.ba));
  const uint bytes_per_block_log2 = 3u;
#else
  uint format = (c.dest_info >> 7u) & 63u;
  uint words[2];
  uint bytes_per_block_log2 = 2u;
  switch (format) {
    case 7u:  // k_2_10_10_10
    case 54u: {  // k_2_10_10_10_AS_16_16_16_16
      uvec3 rgb = uvec3(round(clamp(color.rgb, 0.0, 1.0) * 1023.0));
      words[0] = rgb.r | (rgb.g << 10u) | (rgb.b << 20u) |
                 (uint(round(clamp(color.a, 0.0, 1.0) * 3.0)) << 30u);
    } break;
    case 31u:  // k_16_16_FLOAT
      words[0] = packHalf2x16(color.rg);
      break;
    case 32u:  // k_16_16_16_16_FLOAT
      words[0] = packHalf2x16(color.rg);
      words[1] = packHalf2x16(color.ba);
      bytes_per_block_log2 = 3u;
      break;
    case 36u:  // k_32_FLOAT
      words[0] = floatBitsToUint(color.r);
      break;
    default: {  // k_8_8_8_8 and its _A / AS_16_16_16_16 forms
      uvec4 b = uvec4(round(clamp(color, 0.0, 1.0) * 255.0));
      words[0] = b.r | (b.g << 8u) | (b.b << 16u) | (b.a << 24u);
    } break;
  }
#endif
  uvec2 dest_position =
      pixel_index + (((uvec2(c.dest_coordinate_info) >> uvec2(20u, 24u)) & 15u) << 3u);
  uint pitch_macro_tiles = c.dest_coordinate_info & ((1u << 10u) - 1u);
  uint dest_address =
      uint(TiledAddress2D(ivec2(dest_position), pitch_macro_tiles, bytes_per_block_log2)) +
      c.dest_base;
  uint endian = c.dest_info & 7u;
#ifdef TEXTURE_WRITE_RGBA16F
  dest[dest_address >> 3u] = uvec2(EndianSwap32(words[0], endian), EndianSwap32(words[1], endian));
#else
  dest[dest_address >> 2u] = EndianSwap32(words[0], endian);
  if (bytes_per_block_log2 == 3u) {
    dest[(dest_address >> 2u) + 1u] = EndianSwap32(words[1], endian);
  }
#endif
}
)glsl";

// The destination formats kTextureWriteShader packs (xenos::ColorFormat).
bool TextureWriteFormat(xenos::ColorFormat format) {
  switch (format) {
    case xenos::ColorFormat::k_8_8_8_8:
    case xenos::ColorFormat::k_8_8_8_8_A:
    case xenos::ColorFormat::k_8_8_8_8_AS_16_16_16_16:
    case xenos::ColorFormat::k_2_10_10_10:
    case xenos::ColorFormat::k_2_10_10_10_AS_16_16_16_16:
    case xenos::ColorFormat::k_16_16_FLOAT:
    case xenos::ColorFormat::k_16_16_16_16_FLOAT:
    case xenos::ColorFormat::k_32_FLOAT:
      return true;
    default:
      return false;
  }
}

uint32_t CopySampleMask(xenos::CopySampleSelect select) {
  switch (select) {
    case xenos::CopySampleSelect::k0:
    case xenos::CopySampleSelect::k1:
    case xenos::CopySampleSelect::k2:
    case xenos::CopySampleSelect::k3:
      return 1u << uint32_t(select);
    case xenos::CopySampleSelect::k01:
      return 0b0011;
    case xenos::CopySampleSelect::k23:
      return 0b1100;
    default:
      return 0b1111;
  }
}

}  // namespace

ResolveMemory::~ResolveMemory() {
  Shutdown();
}

void ResolveMemory::LogOnce(uint32_t reason_bit, const char* message) {
  if (!(logged_ & reason_bit)) {
    logged_ |= reason_bit;
    REXGPU_WARN("Native renderer: {}", message);
  }
}

bool ResolveMemory::Initialize(Submitter& submitter, RenderTargets& render_targets,
                               NativeSharedMemory& shared_memory) {
  submitter_ = &submitter;
  render_targets_ = &render_targets;
  shared_memory_ = &shared_memory;
  const ui::vulkan::VulkanDevice* vulkan_device = submitter.vulkan_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // The EDRAM buffer.
  if (!util::CreateDedicatedAllocationBuffer(vulkan_device, kEdramBufferSize,
                                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                             util::MemoryPurpose::kDeviceLocal, edram_buffer_,
                                             edram_memory_)) {
    return false;
  }

  // Set layouts.
  VkDescriptorSetLayoutBinding storage_binding = {};
  storage_binding.binding = 0;
  storage_binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  storage_binding.descriptorCount = 1;
  storage_binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  VkDescriptorSetLayoutCreateInfo set_layout_info = {};
  set_layout_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  set_layout_info.bindingCount = 1;
  set_layout_info.pBindings = &storage_binding;
  if (dfn.vkCreateDescriptorSetLayout(device, &set_layout_info, nullptr, &storage_set_layout_) !=
      VK_SUCCESS) {
    return false;
  }
  VkDescriptorSetLayoutBinding source_bindings[2] = {};
  for (uint32_t i = 0; i < 2; ++i) {
    source_bindings[i].binding = i;
    source_bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    source_bindings[i].descriptorCount = 1;
    source_bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  set_layout_info.bindingCount = 2;
  set_layout_info.pBindings = source_bindings;
  if (dfn.vkCreateDescriptorSetLayout(device, &set_layout_info, nullptr, &source_set_layout_) !=
      VK_SUCCESS) {
    return false;
  }

  // Transient destination sets (when the shared memory can't be bound whole).
  VkDescriptorPoolSize transient_size = {};
  transient_size.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  transient_size.descriptorCount = kTransientSets;
  VkDescriptorPoolCreateInfo transient_pool_info = {};
  transient_pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  transient_pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
  transient_pool_info.maxSets = kTransientSets;
  transient_pool_info.poolSizeCount = 1;
  transient_pool_info.pPoolSizes = &transient_size;
  if (dfn.vkCreateDescriptorPool(device, &transient_pool_info, nullptr, &transient_pool_) !=
      VK_SUCCESS) {
    return false;
  }
  // ExecuteDeferred's image sources (two sampled images a set, as the
  // targets' sets).
  VkDescriptorPoolSize image_source_size = {};
  image_source_size.type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
  image_source_size.descriptorCount = kTransientSets * 2;
  transient_pool_info.pPoolSizes = &image_source_size;
  if (dfn.vkCreateDescriptorPool(device, &transient_pool_info, nullptr, &image_source_pool_) !=
      VK_SUCCESS) {
    return false;
  }

  // The persistent sets: the EDRAM buffer, and the whole shared memory.
  auto write_storage = [&](VkDescriptorSet set, VkBuffer buffer, VkDeviceSize offset,
                           VkDeviceSize range) {
    VkDescriptorBufferInfo info = {};
    info.buffer = buffer;
    info.offset = offset;
    info.range = range;
    VkWriteDescriptorSet write = {};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = set;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &info;
    dfn.vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
  };
  edram_set_ = AllocateSet(storage_set_layout_);
  if (edram_set_ == VK_NULL_HANDLE) {
    return false;
  }
  write_storage(edram_set_, edram_buffer_, 0, kEdramBufferSize);
  if (vulkan_device->properties().maxStorageBufferRange >= SharedMemory::kBufferSize) {
    shared_memory_set_ = AllocateSet(storage_set_layout_);
    if (shared_memory_set_ == VK_NULL_HANDLE) {
      return false;
    }
    write_storage(shared_memory_set_, shared_memory.buffer(), 0, SharedMemory::kBufferSize);
  }

  // The dump pipelines.
  VkDescriptorSetLayout dump_set_layouts[2] = {source_set_layout_, storage_set_layout_};
  VkPushConstantRange dump_push_constants = {};
  dump_push_constants.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  dump_push_constants.size = sizeof(DumpConstants);
  VkPipelineLayoutCreateInfo layout_info = {};
  layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  layout_info.setLayoutCount = 2;
  layout_info.pSetLayouts = dump_set_layouts;
  layout_info.pushConstantRangeCount = 1;
  layout_info.pPushConstantRanges = &dump_push_constants;
  if (dfn.vkCreatePipelineLayout(device, &layout_info, nullptr, &dump_layout_) != VK_SUCCESS) {
    return false;
  }
  for (uint32_t variant = 0; variant < 4; ++variant) {
    std::string source = "#version 460\n#extension GL_EXT_samplerless_texture_functions : require\n";
    source += "#define SRC_DEPTH " + std::to_string(variant >> 1) + "\n";
    source += "#define SRC_MS " + std::to_string(variant & 1) + "\n";
    source += kDumpShaderHead;
    source += kSourceShaderPart;
    source += kDumpShaderMain;
    std::vector<uint32_t> spirv;
    std::string error;
    if (!vulkan::CompileGlslToSpirv(VK_SHADER_STAGE_COMPUTE_BIT, source, spirv, error)) {
      REXGPU_ERROR("Native renderer: EDRAM dump shader {} failed to compile: {}", variant, error);
      return false;
    }
    dump_pipelines_[variant] = util::CreateComputePipeline(
        vulkan_device, dump_layout_, spirv.data(), spirv.size() * sizeof(uint32_t));
    if (dump_pipelines_[variant] == VK_NULL_HANDLE) {
      return false;
    }
  }

  // The direct resolve pipelines: set 0 the source, set 1 the destination.
  VkPushConstantRange direct_push_constants = {};
  direct_push_constants.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  direct_push_constants.size = sizeof(DirectConstants);
  layout_info.pPushConstantRanges = &direct_push_constants;
  if (dfn.vkCreatePipelineLayout(device, &layout_info, nullptr, &direct_layout_) != VK_SUCCESS) {
    return false;
  }
  for (uint32_t variant = 0; variant < 4; ++variant) {
    std::string source = "#version 460\n#extension GL_EXT_samplerless_texture_functions : require\n";
    source += "#define SRC_DEPTH " + std::to_string(variant >> 1) + "\n";
    source += "#define SRC_MS " + std::to_string(variant & 1) + "\n";
    source += kDirectShaderHead;
    source += kSourceShaderPart;
    source += kDirectShaderSource;
    source += kDirectShaderBody;
    std::vector<uint32_t> spirv;
    std::string error;
    if (!vulkan::CompileGlslToSpirv(VK_SHADER_STAGE_COMPUTE_BIT, source, spirv, error)) {
      // Not fatal: the dump and the copy remain.
      REXGPU_ERROR("Native renderer: direct resolve shader {} failed to compile: {}", variant,
                   error);
      continue;
    }
    direct_pipelines_[variant] = util::CreateComputePipeline(
        vulkan_device, direct_layout_, spirv.data(), spirv.size() * sizeof(uint32_t));
  }
  VkPhysicalDeviceProperties physical_properties;
  vulkan_device->vulkan_instance()->functions().vkGetPhysicalDeviceProperties(
      vulkan_device->physical_device(), &physical_properties);
  const bool intel_integrated =
      physical_properties.vendorID == 0x8086 &&
      physical_properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
  for (uint32_t variant = 0; variant < (intel_integrated ? 3u : 1u); ++variant) {
    std::string source = "#version 460\n";
    if (variant) {
      source += "#define TEXTURE_WRITE_RGBA16F\n";
      if (variant == 1) {
        source += "#define TEXTURE_WRITE_FIXED16\n";
      }
    }
    source += kTextureWriteShader;
    std::vector<uint32_t> spirv;
    std::string error;
    if (vulkan::CompileGlslToSpirv(VK_SHADER_STAGE_COMPUTE_BIT, source, spirv, error)) {
      VkPipeline& pipeline =
          variant ? texture_write_rgba16f_pipelines_[variant - 1] : texture_write_pipeline_;
      pipeline = util::CreateComputePipeline(vulkan_device, direct_layout_, spirv.data(),
                                             spirv.size() * sizeof(uint32_t));
    } else {
      // Not fatal: converting resolves then write their memory at once.
      REXGPU_ERROR("Native renderer: resolve texture write shader {} failed to compile: {}",
                   variant, error);
    }
  }
  // native_resolve_memory_lazy, depth: the stencil snapshot (direct layout)
  // and the write from the texture and the snapshot (its own set 0).
  for (bool byte_store : {false, true}) {
    // SPIR-V 1.0 buffer blocks are Uniform + BufferBlock: the uniform feature.
    if (byte_store && !vulkan_device->properties().uniformAndStorageBuffer8BitAccess) {
      continue;
    }
    std::string source = "#version 460\n";
    if (byte_store) {
      source += "#define STENCIL_BYTE_STORE\n";
    }
    source += kStencilSnapshotShader;
    std::vector<uint32_t> spirv;
    std::string error;
    if (vulkan::CompileGlslToSpirv(VK_SHADER_STAGE_COMPUTE_BIT, source, spirv, error)) {
      VkPipeline& pipeline =
          byte_store ? stencil_snapshot_byte_store_pipeline_ : stencil_snapshot_pipeline_;
      pipeline = util::CreateComputePipeline(
          vulkan_device, direct_layout_, spirv.data(), spirv.size() * sizeof(uint32_t));
    } else {
      REXGPU_ERROR("Native renderer: resolve stencil snapshot shader (byte stores {}) failed to "
                   "compile: {}", byte_store, error);
    }
  }
  {
    VkDescriptorSetLayoutBinding depth_write_bindings[2] = {};
    depth_write_bindings[0].binding = 0;
    depth_write_bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    depth_write_bindings[0].descriptorCount = 1;
    depth_write_bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    depth_write_bindings[1].binding = 1;
    depth_write_bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    depth_write_bindings[1].descriptorCount = 1;
    depth_write_bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo depth_write_set_info = {};
    depth_write_set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    depth_write_set_info.bindingCount = 2;
    depth_write_set_info.pBindings = depth_write_bindings;
    VkDescriptorPoolSize depth_write_sizes[2] = {};
    depth_write_sizes[0].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    depth_write_sizes[0].descriptorCount = kTransientSets;
    depth_write_sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    depth_write_sizes[1].descriptorCount = kTransientSets;
    VkDescriptorPoolCreateInfo depth_write_pool_info = {};
    depth_write_pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    depth_write_pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    depth_write_pool_info.maxSets = kTransientSets;
    depth_write_pool_info.poolSizeCount = 2;
    depth_write_pool_info.pPoolSizes = depth_write_sizes;
    if (dfn.vkCreateDescriptorSetLayout(device, &depth_write_set_info, nullptr,
                                        &depth_write_set_layout_) == VK_SUCCESS &&
        dfn.vkCreateDescriptorPool(device, &depth_write_pool_info, nullptr,
                                   &depth_write_pool_) == VK_SUCCESS) {
      VkDescriptorSetLayout depth_write_set_layouts[2] = {depth_write_set_layout_,
                                                          storage_set_layout_};
      VkPushConstantRange depth_write_push_constants = {};
      depth_write_push_constants.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
      depth_write_push_constants.size = sizeof(DirectConstants);
      VkPipelineLayoutCreateInfo depth_write_layout_info = {};
      depth_write_layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
      depth_write_layout_info.setLayoutCount = 2;
      depth_write_layout_info.pSetLayouts = depth_write_set_layouts;
      depth_write_layout_info.pushConstantRangeCount = 1;
      depth_write_layout_info.pPushConstantRanges = &depth_write_push_constants;
      if (dfn.vkCreatePipelineLayout(device, &depth_write_layout_info, nullptr,
                                     &depth_write_layout_) == VK_SUCCESS) {
        for (bool uniform_stencil : {false, true}) {
          std::string source =
              "#version 460\n#extension GL_EXT_samplerless_texture_functions : require\n"
              "#define DEFERRED_DEPTH_WRITE\n";
          if (uniform_stencil) {
            source += "#define UNIFORM_STENCIL\n";
          }
          source += kDirectShaderHead;
          source += kDepthWriteSource;
          source += kDirectShaderBody;
          std::vector<uint32_t> spirv;
          std::string error;
          if (vulkan::CompileGlslToSpirv(VK_SHADER_STAGE_COMPUTE_BIT, source, spirv, error)) {
            VkPipeline& pipeline = uniform_stencil ? uniform_stencil_depth_write_pipeline_
                                                    : depth_write_pipeline_;
            pipeline = util::CreateComputePipeline(vulkan_device, depth_write_layout_,
                                                   spirv.data(), spirv.size() * sizeof(uint32_t));
          } else {
            REXGPU_ERROR("Native renderer: resolve depth write shader failed to compile: {}", error);
          }
        }
      }
    }
  }

  // The SDK's copy pipelines, with the full constants (the destination base
  // included).
  VkDescriptorSetLayout copy_set_layouts[2] = {storage_set_layout_, storage_set_layout_};
  VkPushConstantRange copy_push_constants = {};
  copy_push_constants.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  copy_push_constants.size = sizeof(draw_util::ResolveCopyShaderConstants);
  layout_info.pSetLayouts = copy_set_layouts;
  layout_info.pPushConstantRanges = &copy_push_constants;
  if (dfn.vkCreatePipelineLayout(device, &layout_info, nullptr, &copy_layout_) != VK_SUCCESS) {
    return false;
  }
  for (size_t i = 0; i < copy_pipelines_.size(); ++i) {
    copy_pipelines_[i] = util::CreateComputePipeline(vulkan_device, copy_layout_,
                                                     kCopyShaders[i].code, kCopyShaders[i].size);
    if (copy_pipelines_[i] == VK_NULL_HANDLE) {
      REXGPU_ERROR("Native renderer: failed to create the resolve copy pipeline {}",
                   draw_util::resolve_copy_shader_info[i].debug_name);
      return false;
    }
  }
  return true;
}

void ResolveMemory::Shutdown() {
  if (!submitter_) {
    return;
  }
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  if (vulkan_device) {
    const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
    const VkDevice device = vulkan_device->device();
    for (VkPipeline& pipeline : copy_pipelines_) {
      util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, pipeline);
    }
    for (VkPipeline& pipeline : dump_pipelines_) {
      util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, pipeline);
    }
    for (VkPipeline& pipeline : direct_pipelines_) {
      util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, pipeline);
    }
    util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, texture_write_pipeline_);
    for (VkPipeline& pipeline : texture_write_rgba16f_pipelines_) {
      util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, pipeline);
    }
    util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, stencil_snapshot_pipeline_);
    util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, stencil_snapshot_byte_store_pipeline_);
    util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, depth_write_pipeline_);
    util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, uniform_stencil_depth_write_pipeline_);
    util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device, depth_write_layout_);
    util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device, depth_write_pool_);
    util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                               depth_write_set_layout_);
    for (auto& [base, snapshot] : stencil_snapshots_) {
      util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, snapshot.buffer);
      util::DestroyAndNullHandle(dfn.vkFreeMemory, device, snapshot.memory);
    }
    util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device, direct_layout_);
    util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device, copy_layout_);
    util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device, dump_layout_);
    for (auto& [target, source] : sources_) {
      if (source.depth_view != VK_NULL_HANDLE) {
        dfn.vkDestroyImageView(device, source.depth_view, nullptr);
      }
      if (source.stencil_view != VK_NULL_HANDLE) {
        dfn.vkDestroyImageView(device, source.stencil_view, nullptr);
      }
    }
    // Destroying the pools frees their sets.
    for (VkDescriptorPool pool : pools_) {
      dfn.vkDestroyDescriptorPool(device, pool, nullptr);
    }
    util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device, transient_pool_);
    util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device, image_source_pool_);
    util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device, source_set_layout_);
    util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device, storage_set_layout_);
    util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, edram_buffer_);
    util::DestroyAndNullHandle(dfn.vkFreeMemory, device, edram_memory_);
  }
  sources_.clear();
  stencil_snapshots_.clear();
  pools_.clear();
  pool_sets_left_ = 0;
  edram_set_ = VK_NULL_HANDLE;
  shared_memory_set_ = VK_NULL_HANDLE;
  logged_ = 0;
  submitter_ = nullptr;
  render_targets_ = nullptr;
  shared_memory_ = nullptr;
}

VkDescriptorSet ResolveMemory::AllocateSet(VkDescriptorSetLayout layout) {
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  if (!pool_sets_left_) {
    VkDescriptorPoolSize pool_sizes[2] = {};
    pool_sizes[0].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    pool_sizes[0].descriptorCount = kSetsPerPool * 2;
    pool_sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    pool_sizes[1].descriptorCount = kSetsPerPool;
    VkDescriptorPoolCreateInfo pool_info = {};
    pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_info.maxSets = kSetsPerPool;
    pool_info.poolSizeCount = 2;
    pool_info.pPoolSizes = pool_sizes;
    VkDescriptorPool pool;
    if (dfn.vkCreateDescriptorPool(device, &pool_info, nullptr, &pool) != VK_SUCCESS) {
      LogOnce(kLogDescriptors, "failed to create a resolve memory descriptor pool");
      return VK_NULL_HANDLE;
    }
    pools_.push_back(pool);
    pool_sets_left_ = kSetsPerPool;
  }
  VkDescriptorSetAllocateInfo allocate_info = {};
  allocate_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  allocate_info.descriptorPool = pools_.back();
  allocate_info.descriptorSetCount = 1;
  allocate_info.pSetLayouts = &layout;
  VkDescriptorSet set;
  if (dfn.vkAllocateDescriptorSets(device, &allocate_info, &set) != VK_SUCCESS) {
    LogOnce(kLogDescriptors, "failed to allocate a resolve memory descriptor set");
    return VK_NULL_HANDLE;
  }
  --pool_sets_left_;
  return set;
}

const ResolveMemory::Source* ResolveMemory::GetSource(RenderTarget& source_target) {
  auto it = sources_.find(&source_target);
  if (it != sources_.end()) {
    return it->second.set != VK_NULL_HANDLE ? &it->second : nullptr;
  }
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  Source& source = sources_[&source_target];
  if (source_target.depth) {
    VkImageViewCreateInfo view_info = {};
    view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_info.image = source_target.image;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = source_target.vk_format;
    view_info.subresourceRange = util::InitializeSubresourceRange(VK_IMAGE_ASPECT_DEPTH_BIT);
    if (dfn.vkCreateImageView(device, &view_info, nullptr, &source.depth_view) != VK_SUCCESS) {
      source.depth_view = VK_NULL_HANDLE;
      return nullptr;
    }
    view_info.subresourceRange = util::InitializeSubresourceRange(VK_IMAGE_ASPECT_STENCIL_BIT);
    if (dfn.vkCreateImageView(device, &view_info, nullptr, &source.stencil_view) != VK_SUCCESS) {
      source.stencil_view = VK_NULL_HANDLE;
      return nullptr;
    }
  }
  source.set = AllocateSet(source_set_layout_);
  if (source.set == VK_NULL_HANDLE) {
    return nullptr;
  }
  VkDescriptorImageInfo image_infos[2] = {};
  VkWriteDescriptorSet writes[2] = {};
  uint32_t write_count = 0;
  auto add_write = [&](VkImageView view, VkImageLayout layout) {
    image_infos[write_count].imageView = view;
    image_infos[write_count].imageLayout = layout;
    VkWriteDescriptorSet& write = writes[write_count];
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = source.set;
    write.dstBinding = write_count;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    write.pImageInfo = &image_infos[write_count];
    ++write_count;
  };
  if (source_target.depth) {
    add_write(source.depth_view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    add_write(source.stencil_view, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
  } else {
    add_write(source_target.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  }
  dfn.vkUpdateDescriptorSets(device, write_count, writes, 0, nullptr);
  return &source;
}

void ResolveMemory::ComputeBarrier(CommandRecorder* command_buffer) {
  VkMemoryBarrier barrier = {};
  barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  command_buffer->CmdVkPipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0,
                                       nullptr, 0, nullptr);
}

bool ResolveMemory::Dump(RenderTarget& target, uint32_t span_base, uint32_t span_pitch,
                         uint32_t span_columns, uint32_t span_rows,
                         xenos::MsaaSamples view_msaa, uint32_t sample_mask) {
  const Source* source = GetSource(target);
  const uint32_t pitch_tiles = PitchTiles(target.surface);
  if (!source || !pitch_tiles || !span_columns || !span_rows || !target.surface.width ||
      !target.surface.height || !target.host_width || !target.host_height) {
    return false;
  }
  const bool multisampled = target.samples != VK_SAMPLE_COUNT_1_BIT;
  CommandRecorder* command_buffer = submitter_->OpenOutsideRenderPass(
      RenderPassEnd::kResolve, target.depth   ? GpuKind::kResolveDumpDepth
                               : multisampled ? GpuKind::kResolveDumpMsaa
                                              : GpuKind::kResolveDump);
  if (command_buffer == nullptr) {
    return false;
  }
  render_targets_->Transition(command_buffer, target,
                              target.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                           : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  // After the previous copy's reads of the EDRAM buffer.
  ComputeBarrier(command_buffer);
  command_buffer->CmdVkBindPipeline(
      VK_PIPELINE_BIND_POINT_COMPUTE,
      dump_pipelines_[(uint32_t(target.depth) << 1) | uint32_t(multisampled)]);
  VkDescriptorSet sets[2] = {source->set, edram_set_};
  command_buffer->CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, dump_layout_, 0, 2, sets,
                                          0, nullptr);
  DumpConstants constants = {};
  constants.span_base = span_base;
  constants.span_pitch = span_pitch;
  constants.span_columns = span_columns;
  constants.span_rows = span_rows;
  constants.base_tiles = target.surface.base_tiles;
  constants.pitch_tiles = pitch_tiles;
  constants.msaa_samples = uint32_t(target.msaa);
  constants.format = target.format;
  constants.format_ints_log2 = uint32_t(target.surface.is_64bpp);
  constants.surface_width = target.surface.width;
  constants.surface_height = target.surface.height;
  constants.tile_count = render_targets_->tile_count();
  constants.view_msaa_samples = uint32_t(view_msaa);
  constants.sample_mask = sample_mask;
  constants.scale4 = target.scale4;
  constants.host_max_x = target.host_width - 1;
  constants.host_max_y = target.host_height - 1;
  command_buffer->CmdVkPushConstants(dump_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                     sizeof(constants), &constants);
  const uint32_t span_width_samples =
      span_columns * (xenos::kEdramTileWidthSamples >> uint32_t(target.surface.is_64bpp));
  command_buffer->CmdVkDispatch(
      (span_width_samples + kDumpGroupWidth - 1) / kDumpGroupWidth,
      (span_rows * xenos::kEdramTileHeightSamples + kDumpGroupHeight - 1) / kDumpGroupHeight, 1);
  ComputeBarrier(command_buffer);
  return true;
}

bool ResolveMemory::Resolve(const RegisterFile& regs, const memory::Memory& memory,
                            RenderTarget& source, uint32_t& written_start_out,
                            uint32_t& written_length_out, DeferredWrite* defer) {
  if (defer) {
    defer->valid = false;
  }
  written_start_out = 0;
  written_length_out = 0;
  if (!submitter_) {
    return false;
  }
  draw_util::ResolveInfo resolve_info;
  if (!draw_util::GetResolveInfo(regs, memory, 1, 1, render_targets_->tile_count(), false, false,
                                 resolve_info) ||
      !resolve_info.copy_dest_extent_length || !resolve_info.coordinate_info.width_div_8 ||
      !resolve_info.height_div_8) {
    return false;
  }
  if (defer) {
    defer->coverage = {resolve_info.copy_dest_base,
                       resolve_info.copy_dest_coordinate_info.packed,
                       uint32_t(resolve_info.coordinate_info.width_div_8),
                       resolve_info.height_div_8, resolve_info.copy_dest_info.value};
  }
  draw_util::ResolveCopyShaderConstants constants;
  uint32_t group_count_x, group_count_y;
  draw_util::ResolveCopyShaderIndex copy_shader =
      resolve_info.GetCopyShader(1, 1, constants, group_count_x, group_count_y);
  if (copy_shader == draw_util::ResolveCopyShaderIndex::kUnknown || !group_count_x ||
      !group_count_y) {
    return false;
  }

  // native_resolve_direct: the fast 32bpp copy from the target itself when it
  // is the resolve's surface (the copy's pixel is the target's pixel).
  const bool is_depth = resolve_info.IsCopyingDepth();
  const draw_util::ResolveEdramInfo edram_info =
      is_depth ? resolve_info.depth_edram_info : resolve_info.color_edram_info;
  const Source* direct_source = nullptr;
  VkPipeline direct_pipeline = VK_NULL_HANDLE;
  DirectConstants direct = {};
  if (REXCVAR_GET(native_resolve_direct) &&
      (copy_shader == draw_util::ResolveCopyShaderIndex::kFast32bpp1x2xMSAA ||
       copy_shader == draw_util::ResolveCopyShaderIndex::kFast32bpp4xMSAA)) {
    const uint32_t tile_count = render_targets_->tile_count();
    const uint32_t original_base =
        is_depth ? resolve_info.depth_original_base : resolve_info.color_original_base;
    const uint32_t pitch_tiles = edram_info.pitch_tiles;
    const bool multisampled = source.samples != VK_SAMPLE_COUNT_1_BIT;
    const VkPipeline pipeline =
        direct_pipelines_[(uint32_t(source.depth) << 1) | uint32_t(multisampled)];
    if (pipeline != VK_NULL_HANDLE && bool(source.depth) == is_depth &&
        !source.surface.is_64bpp && !edram_info.format_is_64bpp && pitch_tiles &&
        source.surface.base_tiles % tile_count == original_base &&
        PitchTiles(source.surface) == pitch_tiles && source.msaa == edram_info.msaa_samples &&
        source.format == edram_info.format && source.host_width && source.host_height) {
      direct_source = GetSource(source);
    }
    if (direct_source) {
      direct_pipeline = pipeline;
      // The copy's first pixel: the whole tiles GetResolveInfo moved the base
      // by (rows of the pitch, then columns), and the offset within them.
      const uint32_t moved = (edram_info.base_tiles + tile_count - original_base) % tile_count;
      const uint32_t tile_width_pixels =
          xenos::kEdramTileWidthSamples >>
          uint32_t(edram_info.msaa_samples >= xenos::MsaaSamples::k4X);
      const uint32_t tile_height_pixels =
          xenos::kEdramTileHeightSamples >>
          uint32_t(edram_info.msaa_samples >= xenos::MsaaSamples::k2X);
      direct.origin_x = (moved % pitch_tiles) * tile_width_pixels +
                        (uint32_t(resolve_info.coordinate_info.edram_offset_x_div_8) << 3);
      direct.origin_y = (moved / pitch_tiles) * tile_height_pixels +
                        (uint32_t(resolve_info.coordinate_info.edram_offset_y_div_8) << 3);
      direct.format = source.format;
      // XeResolveFirstSampleIndex; 2x has guest sample 0 at host sample 1 (as
      // the dump reads it).
      const uint32_t select = uint32_t(resolve_info.copy_dest_coordinate_info.copy_sample_select);
      uint32_t first_sample = select <= uint32_t(xenos::CopySampleSelect::k3) ? select
                              : select == uint32_t(xenos::CopySampleSelect::k23) ? 2u
                                                                                  : 0u;
      if (source.msaa == xenos::MsaaSamples::k2X) {
        first_sample ^= 1u;
      }
      direct.host_sample = multisampled ? first_sample : 0u;
      direct.scale4 = source.scale4;
      direct.host_max_x = source.host_width - 1;
      direct.host_max_y = source.host_height - 1;
    }
  }

  // native_resolve_memory_lazy: a converting copy (the SDK's full 32 / 64bpp
  // shader) of one sample from the target's (0, 0), when the target is the
  // resolve's surface, into a format the texture write packs: only prepared
  // (no dump now).
  bool converting_defer = false;
  if (defer && !direct_source && !is_depth && source.samples == VK_SAMPLE_COUNT_1_BIT &&
      texture_write_pipeline_ != VK_NULL_HANDLE && shared_memory_set_ != VK_NULL_HANDLE &&
      (copy_shader == draw_util::ResolveCopyShaderIndex::kFull32bpp ||
       copy_shader == draw_util::ResolveCopyShaderIndex::kFull64bpp)) {
    const auto dest_info = regs.Get<reg::RB_COPY_DEST_INFO>();
    const bool float_format =
        dest_info.copy_dest_format == xenos::ColorFormat::k_16_16_FLOAT ||
        dest_info.copy_dest_format == xenos::ColorFormat::k_16_16_16_16_FLOAT ||
        dest_info.copy_dest_format == xenos::ColorFormat::k_32_FLOAT;
    const bool number_ok =
        dest_info.copy_dest_number == xenos::SurfaceNumberFormat::kUnsignedRepeatingFraction ||
        (float_format && dest_info.copy_dest_number == xenos::SurfaceNumberFormat::kFloat);
    const uint32_t tile_count = render_targets_->tile_count();
    const uint32_t original_base = resolve_info.color_original_base;
    const uint32_t pitch_tiles = edram_info.pitch_tiles;
    using SourceFormat = xenos::ColorRenderTargetFormat;
    const auto edram_format = SourceFormat(edram_info.format);
    // The target cache key drops the alias's blend-precision modifier. The
    // texture write handles both encodings of the same 7e3 storage format.
    const bool matching_7e3_alias =
        REXCVAR_GET(native_resolve_direct_converting) &&
        dest_info.copy_dest_format == xenos::ColorFormat::k_16_16_16_16_FLOAT &&
        edram_format == SourceFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16 &&
        SourceFormat(source.format) == xenos::GetStorageColorFormat(edram_format);
    if (TextureWriteFormat(dest_info.copy_dest_format) && number_ok &&
        !dest_info.copy_dest_exp_bias && !dest_info.copy_dest_array &&
        uint32_t(dest_info.copy_dest_endian) <= uint32_t(xenos::Endian128::k16in32) &&
        pitch_tiles && !source.depth && source.surface.base_tiles % tile_count == original_base &&
        PitchTiles(source.surface) == pitch_tiles && source.msaa == edram_info.msaa_samples &&
        (source.format == edram_info.format || matching_7e3_alias) && source.host_width &&
        source.host_height && edram_info.base_tiles % tile_count == original_base &&
        !resolve_info.coordinate_info.edram_offset_x_div_8 &&
        !resolve_info.coordinate_info.edram_offset_y_div_8) {
      converting_defer = true;
    }
  }
  // The source's samples over the copied tiles (the source owns them):
  // those the copy reads (native_resolve_dump_samples).
  uint32_t dump_base = 0, dump_row_length_used = 0, dump_rows = 0, dump_pitch = 0;
  uint32_t dump_sample_mask = 0b1111;
  if (!direct_source) {
    resolve_info.GetCopyEdramTileSpan(dump_base, dump_row_length_used, dump_rows, dump_pitch);
    dump_sample_mask =
        REXCVAR_GET(native_resolve_dump_samples)
            ? CopySampleMask(resolve_info.copy_dest_coordinate_info.copy_sample_select)
            : 0b1111;
    if (!converting_defer &&
        !Dump(source, dump_base, dump_pitch, dump_row_length_used, dump_rows,
              edram_info.msaa_samples, dump_sample_mask)) {
      return false;
    }
  }

  // The destination: the guest's data around the copy first (partial tiles).
  uint32_t dest_range = resolve_info.copy_dest_extent_start - resolve_info.copy_dest_base +
                        resolve_info.copy_dest_extent_length;
  if (!shared_memory_->RequestRange(resolve_info.copy_dest_extent_start,
                                    resolve_info.copy_dest_extent_length,
                                    SharedMemory::RequestKind::kResolve)) {
    LogOnce(kLogDestMemory, "a resolve destination's memory couldn't be made resident");
    return false;
  }
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  VkDescriptorSet dest_set = shared_memory_set_;
  if (dest_set == VK_NULL_HANDLE) {
    // A set over the destination, its offset aligned as the device needs.
    VkDeviceSize alignment =
        std::max(vulkan_device->properties().minStorageBufferOffsetAlignment, VkDeviceSize(1));
    VkDeviceSize offset = VkDeviceSize(resolve_info.copy_dest_base) / alignment * alignment;
    VkDescriptorSetAllocateInfo allocate_info = {};
    allocate_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocate_info.descriptorPool = transient_pool_;
    allocate_info.descriptorSetCount = 1;
    allocate_info.pSetLayouts = &storage_set_layout_;
    if (dfn.vkAllocateDescriptorSets(device, &allocate_info, &dest_set) != VK_SUCCESS) {
      LogOnce(kLogDescriptors, "out of resolve destination descriptor sets");
      return false;
    }
    VkDescriptorBufferInfo info = {};
    info.buffer = shared_memory_->buffer();
    info.offset = offset;
    info.range = VkDeviceSize(resolve_info.copy_dest_base) - offset + dest_range;
    VkWriteDescriptorSet write = {};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = dest_set;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &info;
    dfn.vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    constants.dest_base -= uint32_t(offset);
    VkDescriptorPool pool = transient_pool_;
    submitter_->DestroyAfter([vulkan_device, pool, dest_set]() {
      vulkan_device->functions().vkFreeDescriptorSets(vulkan_device->device(), pool, 1, &dest_set);
    });
  }
  if (direct_source) {
    direct.edram_info = constants.dest_relative.edram_info.packed;
    direct.coordinate_info = constants.dest_relative.coordinate_info.packed;
    direct.dest_info = constants.dest_relative.dest_info.value;
    direct.dest_coordinate_info = constants.dest_relative.dest_coordinate_info.packed;
    direct.dest_base = constants.dest_base;
    uint32_t direct_words[12];
    static_assert(sizeof(direct_words) == sizeof(DirectConstants));
    std::memcpy(direct_words, &direct, sizeof(direct));
    // native_resolve_memory_lazy: a colour copy of one sample from the
    // target's (0, 0), into the whole shared memory set (not a transient one
    // tied to this submission), only prepared.
    if (defer && source.samples == VK_SAMPLE_COUNT_1_BIT && !direct.origin_x &&
        !direct.origin_y && dest_set == shared_memory_set_ &&
        direct_pipeline == direct_pipelines_[is_depth ? 2 : 0]) {
      defer->depth = is_depth;
      std::memcpy(defer->constants, direct_words, sizeof(direct_words));
      defer->groups_x = resolve_info.coordinate_info.width_div_8;
      defer->groups_y = resolve_info.height_div_8;
      defer->width = uint32_t(resolve_info.coordinate_info.width_div_8) << 3;
      defer->height = resolve_info.height_div_8 << 3;
      defer->written_start = resolve_info.copy_dest_extent_start;
      defer->written_length = resolve_info.copy_dest_extent_length;
      defer->valid = true;
      written_start_out = resolve_info.copy_dest_extent_start;
      written_length_out = resolve_info.copy_dest_extent_length;
      return true;
    }
    CommandRecorder* command_buffer =
        submitter_->OpenOutsideRenderPass(RenderPassEnd::kResolve, GpuKind::kResolveMemory);
    if (command_buffer == nullptr) {
      return false;
    }
    render_targets_->Transition(command_buffer, source,
                                source.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                             : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    // A pixel an invocation, 8x8 a group: the copy's width and height are
    // multiples of 8.
    if (!RecordDirect(direct_words, resolve_info.coordinate_info.width_div_8,
                      resolve_info.height_div_8, direct_source->set, dest_set,
                      direct_pipeline, resolve_info.copy_dest_extent_start,
                      resolve_info.copy_dest_extent_length)) {
      return false;
    }
    if (!(logged_ & kLogDirect)) {
      logged_ |= kLogDirect;
      REXGPU_INFO(
          "Native renderer: first direct resolve (native_resolve_direct): {} format {} {}x "
          "pitch {} tiles, from {},{} {}x{} pixels",
          is_depth ? "depth" : "colour", source.format, 1u << uint32_t(source.msaa),
          edram_info.pitch_tiles, direct.origin_x, direct.origin_y,
          uint32_t(resolve_info.coordinate_info.width_div_8) << 3,
          resolve_info.height_div_8 << 3);
    }
    written_start_out = resolve_info.copy_dest_extent_start;
    written_length_out = resolve_info.copy_dest_extent_length;
    return true;
  }
  if (converting_defer && dest_set == shared_memory_set_) {
    defer->converting = true;
    defer->constants[0] = constants.dest_relative.edram_info.packed;
    defer->constants[1] = constants.dest_relative.coordinate_info.packed;
    defer->constants[2] = constants.dest_relative.dest_info.value;
    defer->constants[3] = constants.dest_relative.dest_coordinate_info.packed;
    defer->constants[4] = constants.dest_base;
    defer->constants[5] = resolve_info.height_div_8 << 3;
    defer->groups_x = resolve_info.coordinate_info.width_div_8;
    defer->groups_y = resolve_info.height_div_8;
    defer->width = uint32_t(resolve_info.coordinate_info.width_div_8) << 3;
    defer->height = resolve_info.height_div_8 << 3;
    defer->written_start = resolve_info.copy_dest_extent_start;
    defer->written_length = resolve_info.copy_dest_extent_length;
    defer->dump_base = dump_base;
    defer->dump_pitch = dump_pitch;
    defer->dump_row_length = dump_row_length_used;
    defer->dump_rows = dump_rows;
    defer->dump_msaa = edram_info.msaa_samples;
    defer->dump_sample_mask = dump_sample_mask;
    defer->copy_shader = uint32_t(copy_shader);
    static_assert(sizeof(constants) <= sizeof(defer->copy_constants));
    std::memcpy(defer->copy_constants, &constants, sizeof(constants));
    defer->copy_groups_x = group_count_x;
    defer->copy_groups_y = group_count_y;
    defer->valid = true;
    written_start_out = resolve_info.copy_dest_extent_start;
    written_length_out = resolve_info.copy_dest_extent_length;
    return true;
  }
  if (converting_defer &&
      !Dump(source, dump_base, dump_pitch, dump_row_length_used, dump_rows,
            edram_info.msaa_samples, dump_sample_mask)) {
    return false;
  }
  shared_memory_->Use(NativeSharedMemory::Usage::kComputeWrite,
                      std::make_pair(resolve_info.copy_dest_extent_start,
                                     resolve_info.copy_dest_extent_length));
  CommandRecorder* command_buffer =
      submitter_->OpenOutsideRenderPass(RenderPassEnd::kResolve, GpuKind::kResolveMemory);
  if (command_buffer == nullptr) {
    return false;
  }
  command_buffer->CmdVkBindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE,
                                    copy_pipelines_[size_t(copy_shader)]);
  VkDescriptorSet sets[2] = {edram_set_, dest_set};
  command_buffer->CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, copy_layout_, 0, 2, sets,
                                          0, nullptr);
  command_buffer->CmdVkPushConstants(copy_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                     sizeof(constants), &constants);
  command_buffer->CmdVkDispatch(group_count_x, group_count_y, 1);
  written_start_out = resolve_info.copy_dest_extent_start;
  written_length_out = resolve_info.copy_dest_extent_length;
  return true;
}

bool ResolveMemory::RecordDirect(const uint32_t (&constants)[12], uint32_t groups_x,
                                 uint32_t groups_y, VkDescriptorSet source_set,
                                 VkDescriptorSet dest_set, VkPipeline pipeline,
                                 uint32_t written_start, uint32_t written_length) {
  if (pipeline == VK_NULL_HANDLE || source_set == VK_NULL_HANDLE || dest_set == VK_NULL_HANDLE ||
      !groups_x || !groups_y) {
    return false;
  }
  shared_memory_->Use(NativeSharedMemory::Usage::kComputeWrite,
                      std::make_pair(written_start, written_length));
  CommandRecorder* command_buffer =
      submitter_->OpenOutsideRenderPass(RenderPassEnd::kResolve, GpuKind::kResolveMemory);
  if (command_buffer == nullptr) {
    return false;
  }
  command_buffer->CmdVkBindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  VkDescriptorSet sets[2] = {source_set, dest_set};
  command_buffer->CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, direct_layout_, 0, 2,
                                          sets, 0, nullptr);
  command_buffer->CmdVkPushConstants(direct_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                     sizeof(constants), constants);
  command_buffer->CmdVkDispatch(groups_x, groups_y, 1);
  ++direct_resolves_;
  return true;
}

VkPipeline ResolveMemory::GetTextureWritePipeline(const DeferredWrite& write) {
  const reg::RB_COPY_DEST_INFO info{.value = write.constants[2]};
  if (info.copy_dest_format == xenos::ColorFormat::k_16_16_16_16_FLOAT &&
      !(write.constants[4] & 7) && REXCVAR_GET(native_resolve_vector_rgba16f)) {
    using Format = xenos::ColorRenderTargetFormat;
    const auto format = Format((write.constants[0] >> 26) & 15);
    VkPipeline specialized = VK_NULL_HANDLE;
    if (format == Format::k_16_16_16_16) {
      specialized = texture_write_rgba16f_pipelines_[0];
    } else if (format == Format::k_2_10_10_10_FLOAT ||
               format == Format::k_2_10_10_10_FLOAT_AS_16_16_16_16) {
      specialized = texture_write_rgba16f_pipelines_[1];
    }
    if (specialized != VK_NULL_HANDLE) {
      if (!(logged_ & kLogVectorRgba16f)) {
        logged_ |= kLogVectorRgba16f;
        REXGPU_INFO("Native renderer: first vector RGBA16F guest-memory resolve, {}x{}",
                    write.width, write.height);
      }
      return specialized;
    }
  }
  return texture_write_pipeline_;
}

bool ResolveMemory::ExecuteDeferred(const DeferredWrite& write, RenderTarget& source) {
  if (!submitter_ || !write.valid || source.depth != write.depth) {
    return false;
  }
  if (write.converting) {
    // Preparation already checked matching EDRAM base, pitch, format and sample
    // count, a zero origin, and the destination's tiling and exponent bias.
    // The target still holds the pixels at this call, before the resolve's clears.
    const reg::RB_COPY_DEST_INFO dest_info{.value = write.constants[2]};
    using SourceFormat = xenos::ColorRenderTargetFormat;
    const auto source_format = SourceFormat(source.format);
    if (REXCVAR_GET(native_resolve_direct_converting) &&
        dest_info.copy_dest_format == xenos::ColorFormat::k_16_16_16_16_FLOAT &&
        (source_format == SourceFormat::k_2_10_10_10_FLOAT ||
         source_format == SourceFormat::k_16_16_16_16) &&
        source.scale4 == kScale4Min && write.width <= source.surface.width &&
        write.height <= source.surface.height && write.width <= source.host_width &&
        write.height <= source.host_height) {
      const Source* target_source = GetSource(source);
      if (target_source) {
        CommandRecorder* command_buffer =
            submitter_->OpenOutsideRenderPass(RenderPassEnd::kResolve, GpuKind::kResolveMemory);
        if (command_buffer == nullptr) {
          return false;
        }
        render_targets_->Transition(command_buffer, source,
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (RecordDirect(write.constants, write.groups_x, write.groups_y, target_source->set,
                         shared_memory_set_, GetTextureWritePipeline(write), write.written_start,
                         write.written_length)) {
          if (!(logged_ & kLogDirectConverting)) {
            logged_ |= kLogDirectConverting;
            REXGPU_INFO(
                "Native renderer: first direct converting resolve "
                "(native_resolve_direct_converting): colour format {} to RGBA16F, {}x{}",
                source.format, write.width, write.height);
          }
          return true;
        }
      }
    }
    // As Resolve would have: the dump, then the SDK's copy.
    if (write.copy_shader >= copy_pipelines_.size() ||
        copy_pipelines_[write.copy_shader] == VK_NULL_HANDLE ||
        !Dump(source, write.dump_base, write.dump_pitch, write.dump_row_length, write.dump_rows,
              write.dump_msaa, write.dump_sample_mask)) {
      return false;
    }
    shared_memory_->Use(NativeSharedMemory::Usage::kComputeWrite,
                        std::make_pair(write.written_start, write.written_length));
    CommandRecorder* command_buffer =
        submitter_->OpenOutsideRenderPass(RenderPassEnd::kResolve, GpuKind::kResolveMemory);
    if (command_buffer == nullptr) {
      return false;
    }
    command_buffer->CmdVkBindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE,
                                      copy_pipelines_[write.copy_shader]);
    VkDescriptorSet sets[2] = {edram_set_, shared_memory_set_};
    command_buffer->CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, copy_layout_, 0, 2,
                                            sets, 0, nullptr);
    command_buffer->CmdVkPushConstants(copy_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                       sizeof(draw_util::ResolveCopyShaderConstants),
                                       write.copy_constants);
    command_buffer->CmdVkDispatch(write.copy_groups_x, write.copy_groups_y, 1);
    return true;
  }
  const Source* target_source = GetSource(source);
  if (!target_source) {
    return false;
  }
  CommandRecorder* command_buffer =
      submitter_->OpenOutsideRenderPass(RenderPassEnd::kResolve, GpuKind::kResolveMemory);
  if (command_buffer == nullptr) {
    return false;
  }
  render_targets_->Transition(command_buffer, source,
                              write.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                          : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  return RecordDirect(write.constants, write.groups_x, write.groups_y, target_source->set,
                      shared_memory_set_, direct_pipelines_[write.depth ? 2 : 0],
                      write.written_start, write.written_length);
}

bool ResolveMemory::ExecuteDeferred(const DeferredWrite& write, VkImageView view,
                                    uint32_t view_width, uint32_t view_height, uint32_t scale4) {
  if (!submitter_ || !write.valid || view == VK_NULL_HANDLE ||
      !DeferredWriteFitsImage(write.width, write.height, write.converting, write.depth,
                              view_width, view_height, scale4) ||
      image_source_pool_ == VK_NULL_HANDLE) {
    return false;
  }
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  VkDescriptorSetAllocateInfo allocate_info = {};
  allocate_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  allocate_info.descriptorPool = image_source_pool_;
  allocate_info.descriptorSetCount = 1;
  allocate_info.pSetLayouts = &source_set_layout_;
  VkDescriptorSet set;
  if (dfn.vkAllocateDescriptorSets(device, &allocate_info, &set) != VK_SUCCESS) {
    LogOnce(kLogDescriptors, "out of deferred resolve source descriptor sets");
    return false;
  }
  VkDescriptorImageInfo image_info = {};
  image_info.imageView = view;
  image_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkWriteDescriptorSet descriptor_write = {};
  descriptor_write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  descriptor_write.dstSet = set;
  descriptor_write.dstBinding = 0;
  descriptor_write.descriptorCount = 1;
  descriptor_write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
  descriptor_write.pImageInfo = &image_info;
  dfn.vkUpdateDescriptorSets(device, 1, &descriptor_write, 0, nullptr);
  VkDescriptorPool pool = image_source_pool_;
  submitter_->DestroyAfter([vulkan_device, pool, set]() {
    vulkan_device->functions().vkFreeDescriptorSets(vulkan_device->device(), pool, 1, &set);
  });
  if (write.converting) {
    return RecordDirect(write.constants, write.groups_x, write.groups_y, set, shared_memory_set_,
                        GetTextureWritePipeline(write), write.written_start, write.written_length);
  }
  // The image at its scale (1x: its own size, pixel (x, y) is texel (x, y)).
  DirectConstants direct;
  std::memcpy(&direct, write.constants, sizeof(direct));
  direct.origin_x = 0;
  direct.origin_y = 0;
  direct.host_sample = 0;
  direct.scale4 = scale4;
  direct.host_max_x = view_width - 1;
  direct.host_max_y = view_height - 1;
  uint32_t words[12];
  std::memcpy(words, &direct, sizeof(words));
  return RecordDirect(words, write.groups_x, write.groups_y, set, shared_memory_set_,
                      direct_pipelines_[0], write.written_start, write.written_length);
}

ResolveMemory::StencilSnapshot ResolveMemory::SnapshotStencil(
    RenderTarget& source, const DeferredWrite& write, uint32_t dest_base) {
  if (!submitter_ || !write.valid || !write.depth || !source.depth ||
      source.samples != VK_SAMPLE_COUNT_1_BIT || source.scale4 != kScale4Min ||
      !write.width || !write.height || write.width > source.host_width ||
      write.height > source.host_height || (write.width & 3)) {
    return {};
  }
  if (uniform_stencil_depth_write_pipeline_ != VK_NULL_HANDLE &&
      REXCVAR_GET(native_resolve_uniform_stencil)) {
    const Rect rect{0, 0, int32_t(write.width), int32_t(write.height)};
    auto uniform = source.GetUniformStencil(rect);
    if (!uniform && source.uniform.Any(1) && write.width <= source.surface.width &&
        write.height <= source.surface.height) {
      bool all_tiles = true;
      ForEachTile(source.surface, rect, render_targets_->tile_count(), [&](uint32_t tile) {
        all_tiles = all_tiles && source.uniform.Has(1, tile);
      });
      if (all_tiles) {
        uniform = uint8_t(source.uniform.value(1) & 0xFF);
      }
    }
    if (uniform) {
      if (!(logged_ & kLogUniformStencil)) {
        logged_ |= kLogUniformStencil;
        REXGPU_INFO("Native renderer: first uniform stencil snapshot as one byte, {}x{}, value {}",
                    write.width, write.height, uint32_t(*uniform));
      }
      return {VK_NULL_HANDLE, 1u + *uniform};
    }
  }
  const bool byte_store = stencil_snapshot_byte_store_pipeline_ != VK_NULL_HANDLE &&
                          REXCVAR_GET(native_resolve_stencil_byte_store);
  const VkPipeline snapshot_pipeline =
      byte_store ? stencil_snapshot_byte_store_pipeline_ : stencil_snapshot_pipeline_;
  if (snapshot_pipeline == VK_NULL_HANDLE || depth_write_pipeline_ == VK_NULL_HANDLE) {
    return {};
  }
  const Source* target_source = GetSource(source);
  if (!target_source) {
    return {};
  }
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  // The destination's buffer, made larger when needed (the old one released
  // after the submissions that may still read it).
  const VkDeviceSize size = VkDeviceSize(write.width) * write.height;
  auto it = stencil_snapshots_.find(dest_base);
  if (it == stencil_snapshots_.end() || it->second.size < size) {
    // A bounded number of destinations.
    constexpr size_t kMaxStencilSnapshots = 32;
    if (it == stencil_snapshots_.end() && stencil_snapshots_.size() >= kMaxStencilSnapshots) {
      return {};
    }
    StencilSnapshotBuffer snapshot;
    snapshot.size = size;
    if (!util::CreateDedicatedAllocationBuffer(vulkan_device, size,
                                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                               util::MemoryPurpose::kDeviceLocal, snapshot.buffer,
                                               snapshot.memory)) {
      return {};
    }
    if (it != stencil_snapshots_.end()) {
      VkBuffer old_buffer = it->second.buffer;
      VkDeviceMemory old_memory = it->second.memory;
      submitter_->DestroyAfter([vulkan_device, old_buffer, old_memory]() {
        vulkan_device->functions().vkDestroyBuffer(vulkan_device->device(), old_buffer, nullptr);
        vulkan_device->functions().vkFreeMemory(vulkan_device->device(), old_memory, nullptr);
      });
      it->second = snapshot;
    } else {
      it = stencil_snapshots_.emplace(dest_base, snapshot).first;
    }
  }
  const VkBuffer buffer = it->second.buffer;
  VkDescriptorSetAllocateInfo allocate_info = {};
  allocate_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  allocate_info.descriptorPool = transient_pool_;
  allocate_info.descriptorSetCount = 1;
  allocate_info.pSetLayouts = &storage_set_layout_;
  VkDescriptorSet set;
  if (dfn.vkAllocateDescriptorSets(device, &allocate_info, &set) != VK_SUCCESS) {
    LogOnce(kLogDescriptors, "out of resolve stencil snapshot descriptor sets");
    return {};
  }
  VkDescriptorBufferInfo buffer_info = {};
  buffer_info.buffer = buffer;
  buffer_info.range = size;
  VkWriteDescriptorSet descriptor_write = {};
  descriptor_write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  descriptor_write.dstSet = set;
  descriptor_write.descriptorCount = 1;
  descriptor_write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  descriptor_write.pBufferInfo = &buffer_info;
  dfn.vkUpdateDescriptorSets(device, 1, &descriptor_write, 0, nullptr);
  VkDescriptorPool pool = transient_pool_;
  submitter_->DestroyAfter([vulkan_device, pool, set]() {
    vulkan_device->functions().vkFreeDescriptorSets(vulkan_device->device(), pool, 1, &set);
  });
  CommandRecorder* command_buffer =
      submitter_->OpenOutsideRenderPass(RenderPassEnd::kResolve, GpuKind::kResolveMemory);
  if (command_buffer == nullptr) {
    return {};
  }
  render_targets_->Transition(command_buffer, source,
                              VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
  // After an earlier write from the previous snapshot read it.
  VkBufferMemoryBarrier barrier = {};
  barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.buffer = buffer;
  barrier.size = VK_WHOLE_SIZE;
  command_buffer->CmdVkPipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1,
                                       &barrier, 0, nullptr);
  command_buffer->CmdVkBindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, snapshot_pipeline);
  VkDescriptorSet sets[2] = {target_source->set, set};
  command_buffer->CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, direct_layout_, 0, 2,
                                          sets, 0, nullptr);
  uint32_t snapshot_constants[2] = {write.width, write.height};
  command_buffer->CmdVkPushConstants(direct_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                     sizeof(snapshot_constants), snapshot_constants);
  if (byte_store) {
    if (!(logged_ & kLogStencilByteStore)) {
      logged_ |= kLogStencilByteStore;
      REXGPU_INFO("Native renderer: first stencil snapshot with byte stores, {}x{}", write.width,
                  write.height);
    }
    command_buffer->CmdVkDispatch((write.width + 15) / 16, (write.height + 3) / 4, 1);
  } else {
    // Four pixels per invocation, 8x8 invocations per group.
    command_buffer->CmdVkDispatch((write.width / 4 + 7) / 8, (write.height + 7) / 8, 1);
  }
  // Visible to the write that reads it later.
  barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  command_buffer->CmdVkPipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1,
                                       &barrier, 0, nullptr);
  return {buffer, 0};
}

bool ResolveMemory::ExecuteDeferredDepth(const DeferredWrite& write, VkImageView view,
                                        uint32_t view_width, uint32_t view_height,
                                        StencilSnapshot stencil, uint32_t first_row) {
  const bool uniform_stencil = stencil.uniform_byte_plus_one != 0;
  const VkPipeline pipeline = uniform_stencil ? uniform_stencil_depth_write_pipeline_
                                              : depth_write_pipeline_;
  if (!submitter_ || !write.valid || !write.depth || view == VK_NULL_HANDLE ||
      !stencil || view_width < write.width || view_height < write.height ||
      pipeline == VK_NULL_HANDLE || shared_memory_set_ == VK_NULL_HANDLE ||
      (first_row & 31) || first_row >= write.height) {
    return false;
  }
  const uint32_t skipped_bytes = first_row * write.width * sizeof(uint32_t);
  if (skipped_bytes >= write.written_length) {
    return false;
  }
  const ui::vulkan::VulkanDevice* vulkan_device = submitter_->vulkan_device();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  VkDescriptorSetAllocateInfo allocate_info = {};
  allocate_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  allocate_info.descriptorPool = depth_write_pool_;
  allocate_info.descriptorSetCount = 1;
  allocate_info.pSetLayouts = &depth_write_set_layout_;
  VkDescriptorSet set;
  if (dfn.vkAllocateDescriptorSets(device, &allocate_info, &set) != VK_SUCCESS) {
    LogOnce(kLogDescriptors, "out of deferred resolve depth descriptor sets");
    return false;
  }
  VkDescriptorImageInfo image_info = {};
  image_info.imageView = view;
  image_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkDescriptorBufferInfo buffer_info = {};
  buffer_info.buffer = stencil.buffer;
  buffer_info.range = VK_WHOLE_SIZE;
  VkWriteDescriptorSet descriptor_writes[2] = {};
  descriptor_writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  descriptor_writes[0].dstSet = set;
  descriptor_writes[0].dstBinding = 0;
  descriptor_writes[0].descriptorCount = 1;
  descriptor_writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
  descriptor_writes[0].pImageInfo = &image_info;
  descriptor_writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  descriptor_writes[1].dstSet = set;
  descriptor_writes[1].dstBinding = 1;
  descriptor_writes[1].descriptorCount = 1;
  descriptor_writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  descriptor_writes[1].pBufferInfo = &buffer_info;
  // The uniform shader uses only the first descriptor.
  dfn.vkUpdateDescriptorSets(device, uniform_stencil ? 1 : 2, descriptor_writes, 0, nullptr);
  VkDescriptorPool pool = depth_write_pool_;
  submitter_->DestroyAfter([vulkan_device, pool, set]() {
    vulkan_device->functions().vkFreeDescriptorSets(vulkan_device->device(), pool, 1, &set);
  });
  shared_memory_->Use(NativeSharedMemory::Usage::kComputeWrite,
                      std::make_pair(write.written_start + skipped_bytes,
                                     write.written_length - skipped_bytes));
  CommandRecorder* command_buffer =
      submitter_->OpenOutsideRenderPass(RenderPassEnd::kResolve, GpuKind::kResolveMemory);
  if (command_buffer == nullptr) {
    return false;
  }
  command_buffer->CmdVkBindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  VkDescriptorSet sets[2] = {set, shared_memory_set_};
  command_buffer->CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, depth_write_layout_, 0,
                                          2, sets, 0, nullptr);
  // The texture at 1x from (0, 0) (the snapshot's own layout needs nothing).
  DirectConstants direct;
  std::memcpy(&direct, write.constants, sizeof(direct));
  direct.origin_x = 0;
  direct.origin_y = first_row;
  direct.host_sample = stencil.uniform_byte_plus_one;
  direct.scale4 = kScale4Min;
  direct.host_max_x = view_width - 1;
  direct.host_max_y = view_height - 1;
  command_buffer->CmdVkPushConstants(depth_write_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                     sizeof(direct), &direct);
  command_buffer->CmdVkDispatch(write.groups_x, write.groups_y - first_row / 8, 1);
  ++direct_resolves_;
  return true;
}

}  // namespace rex::graphics::native
