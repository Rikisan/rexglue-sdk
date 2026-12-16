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

#include <rex/graphics/flags.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ui/renderdoc_api.h>

REXCVAR_DEFINE_BOOL(gpu_allow_invalid_fetch_constants, false, "GPU",
                    "Allow invalid fetch constants");
REXCVAR_DEFINE_BOOL(gpu_allow_invalid_upload_range, false, "GPU",
                    "Allows games to read data from pages that are marked as no access.");
REXCVAR_DEFINE_BOOL(native_2x_msaa, true, "GPU", "Enable native 2x MSAA");
// Used by both the DXBC and the SPIR-V translators; the DXBC sources are built
// only with D3D12, so the definition must not live there.
REXCVAR_DEFINE_BOOL(draw_resolution_scaled_texture_offsets, true, "GPU/Shader",
                    "Scale texture offsets with draw resolution");
REXCVAR_DEFINE_BOOL(precise_interpolation, true, "GPU",
                    "Interpolate pixel shader inputs manually from the per-vertex values (Vulkan "
                    "with VK_KHR_fragment_shader_barycentric) to avoid host interpolation "
                    "imprecision, which causes noise in games that compare interpolated values "
                    "for equality, such as Perfect Dark Zero and Tenchu Z on Nvidia.")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(depth_float24_round, false, "GPU", "Round float24 depth values");
REXCVAR_DEFINE_BOOL(depth_float24_convert_in_pixel_shader, false, "GPU",
                    "Convert float24 depth in pixel shader");
REXCVAR_DEFINE_BOOL(vulkan_reverse_depth_range, true, "GPU/Vulkan",
                    "Vulkan and the native renderer: a guest viewport with reversed depth gives "
                    "the host viewport a reversed depth range; off: the vertex shader reverses "
                    "Z instead and the range stays ascending, as on Direct3D 12 (diagnostic: "
                    "depth precision of reversed-Z games)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(depth_transfer_not_equal_test, true, "GPU",
                    "Use not-equal test for depth transfer");
REXCVAR_DEFINE_BOOL(gamma_render_target_as_unorm16, true, "GPU",
                    "Use R16G16B16A16_UNORM for gamma render targets (more accurate than sRGB)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_STRING(dump_shaders, "", "GPU", "Path to dump shaders to");
REXCVAR_DEFINE_BOOL(mulsc_round_toward_zero, false, "GPU",
                    "Round mulsc products toward zero instead of to nearest even. This fixes bad "
                    "geometry in several Volition Engine titles and possibly others. This rounding "
                    "behavior hasn't been confirmed on real hardware, so it's disabled by default.")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
// SPIRV-Cross lowers NoContraction to [[clang::optnone]] calls, which Apple GPUs evaluate wrongly
// in the helper lanes of MSAA draws: broken derivatives draw lines along triangle edges.
REXCVAR_DEFINE_BOOL(spirv_pixel_shader_no_contraction, !REX_PLATFORM_MAC, "GPU/Vulkan",
                    "Keep the NoContraction decoration (no fused multiply-add) on pixel shader "
                    "arithmetic. false lets the host compiler fuse multiplies and adds in pixel "
                    "shaders, faster on GPUs where the decoration disables fast paths (Apple "
                    "GPUs via MoltenVK, where it also breaks texture derivatives at triangle "
                    "edges: false by default on macOS); vertex shaders always keep it for "
                    "position invariance");
REXCVAR_DEFINE_BOOL(spirv_fast_zero_products, false, "GPU/Vulkan",
                    "Shader Model 3 multiplication (0 * anything = +0) with one compare and "
                    "select of the product (+-0 or NaN from 0 * Inf become +0) instead of "
                    "comparing both operands with zero. Differs only for a NaN operand times a "
                    "non-zero one (+0, not NaN) and the sign of underflowing products (+0). "
                    "Much faster where the operand check costs (Intel). Address, index and "
                    "memexport math keeps the operand check. Not set anywhere, it is on for "
                    "Intel GPUs (Vulkan); false in a config keeps it off there.")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(spirv_signed_zero_inf_nan_preserve, true, "GPU/Vulkan",
                    "Experimental, for A/B: false leaves out the SignedZeroInfNanPreserve "
                    "execution mode, letting the host compiler assume no NaN, infinity or "
                    "signed zero (faster on Intel in replay). The translation relies on them "
                    "for VFACE, RCPF/RSQF/RSQC, CUBE and NaN to 0 in packed outputs, which may "
                    "then be wrong. true: kept where the device supports it, as before")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(vulkan_exact_vertex_math, false, "GPU/Vulkan",
                    "Compute vertex shader sums, products, RCP, RSQ, SQRT, EXP and LOG as the "
                    "Xenos does, for results that can change by a whole unit: fetch indices, the "
                    "address register, memory exports, floor, trunc and frc. GPUs with the "
                    "round-toward-zero shader mode use it for all vertex math.")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(use_fuzzy_alpha_epsilon, false, "GPU",
                    "Use approximate compare for alpha test values to prevent "
                    "flickering on NVIDIA graphics cards");
REXCVAR_DEFINE_BOOL(gpu_debug_markers, false, "GPU",
                    "Insert debug markers into GPU command streams for tools "
                    "like PIX and RenderDoc. Automatically enabled when "
                    "RenderDoc is detected.");
REXCVAR_DEFINE_BOOL(force_depth_clamp, false, "GPU",
                    "Use host depth clamping instead of near and far plane clipping when "
                    "guest clipping is enabled. X/Y/W clipping is unaffected. On Vulkan, "
                    "this requires depthClamp support.");
REXCVAR_DEFINE_INT32(occlusion_query_fake_lower_threshold, 80, "GPU",
                     "Lower end of the fake sample count value written on "
                     "EVENT_WRITE_ZPD when real occlusion queries are disabled.\n"
                     "-1 writes nothing, resulting in some games that sit and hang.\n"
                     "0 means the fake result stays fully occluded.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_INT32(occlusion_query_fake_upper_threshold, 100, "GPU",
                     "Upper end of the fake sample count value written on "
                     "EVENT_WRITE_ZPD when real occlusion queries are disabled.\n"
                     "Keep this higher than occlusion_query_fake_lower_threshold.\n"
                     "Ignored if occlusion_query_fake_lower_threshold is -1.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(gpu_shader_translation_memo, true, "GPU",
                    "Each shader answers a lookup of the same translation (modification) as its "
                    "last one without searching its translations (performance; off to compare)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(xenos_sample_positions, false, "GPU",
                    "Direct3D 12: rasterize 2x and 4x MSAA render targets at the Xenos sample "
                    "positions, like real hardware, if the GPU and driver support it. Vulkan "
                    "always does where the device supports sample locations.\n"
                    "Only applies to RTV - ROV render targets always use Xenos positions "
                    "since they safely map coverage and calculate depth in-shader.");
// Used by both the DXBC and the SPIR-V translators.
REXCVAR_DEFINE_BOOL(texture_point_snap, false, "GPU",
                    "Snap normalized point sampled 2D texture coordinates to texel centers. Fixes "
                    "texture seams in titles that use virtual textures, e.g. idTech 5, but may "
                    "cause rendering issues in other titles.");

// Used by the SPIR-V translator's backends (xenos on Vulkan, native).
REXCVAR_DEFINE_INT32(stacked_texture_layer_wrap, 0, "GPU",
                     "Stacked textures (2D arrays) of at least this many layers whose fetch "
                     "constant repeats on the layer axis wrap their layer coordinate (looping "
                     "animations stored as layers) instead of clamping it to the first and last "
                     "layer; 0: never (the SDK's clamp). Vulkan only")
    .range(0, 64)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(clamp_relative_float_constants, true, "GPU",
                    "Clamp the index of relatively addressed float constants (c[a0+N], "
                    "c[aL+N]) to the 256 constants in translated shaders, so an index out of "
                    "range can't read outside the constant buffer (on AMD a negative one hung "
                    "the GPU on Direct3D 12). Off: the index as the shader computes it")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

// Read by the xenos command processors (Vulkan, Direct3D 12) at each frame's
// start. The native renderer always compares.
REXCVAR_DEFINE_BOOL(gpu_elide_unchanged_registers, true, "GPU",
                    "Shader constant writes (float, bool / loop, fetch) that leave a value as "
                    "it was change nothing: games rewrite most constants with the values they "
                    "already have, and each such write made the next draw upload the constant "
                    "buffer again. Off: every write invalidates, as before")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

bool IsGpuDebugMarkersEnabled() {
  static bool cached = false;
  static bool result = false;
  if (!cached) {
    cached = true;
    if (REXCVAR_GET(gpu_debug_markers)) {
      result = true;
      REXLOG_INFO("GPU debug markers enabled via CVar");
    } else {
      auto renderdoc_api = rex::ui::RenderDocAPI::CreateIfConnected();
      if (renderdoc_api) {
        result = true;
        REXLOG_INFO("GPU debug markers auto-enabled (RenderDoc detected)");
      }
    }
  }
  return result;
}
