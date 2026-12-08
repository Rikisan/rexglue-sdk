/**
 * @file        graphics/plugin_main.cpp
 * @brief       rexgpu-xenos plugin entry points
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <string_view>

#include <rex/logging.h>
#include <rex/pgo.h>
#include <rex/system/gpu_plugin.h>

#if REX_HAS_D3D12
#include <rex/graphics/d3d12/graphics_system.h>
#include <rex/graphics/d3d12/null_graphics_system.h>
#endif
#if REX_HAS_VULKAN
#include <rex/graphics/vulkan/graphics_system.h>
#include <rex/graphics/vulkan/null_graphics_system.h>
#endif
#if REX_HAS_D3D11
#include <rex/graphics/d3d11/graphics_system.h>
#endif

extern "C" REX_GPU_PLUGIN_EXPORT uint32_t rex_gpu_abi_version(void) {
  return rex::system::kGpuPluginAbiVersion;
}

extern "C" REX_GPU_PLUGIN_EXPORT rex::system::IGraphicsSystem* rex_gpu_create(
    uint32_t abi_version, const rex::system::GpuCreateInfo* info) {
  if (abi_version != rex::system::kGpuPluginAbiVersion) {
    REXLOG_ERROR("rexgpu-xenos: host requested ABI {}, plugin is ABI {}", abi_version,
                 rex::system::kGpuPluginAbiVersion);
    return nullptr;
  }
  if (!info || info->struct_size < sizeof(rex::system::GpuCreateInfo)) {
    REXLOG_ERROR("rexgpu-xenos: invalid GpuCreateInfo");
    return nullptr;
  }

  std::string_view backend = info->backend ? info->backend : "any";
  // No GPU emulation (rex/graphics/null_command_processor.h), only by name,
  // never for "any". "null" takes Vulkan when the plugin has it (the native
  // renderer's API on every platform), else Direct3D 12.
#if REX_HAS_VULKAN
  if (backend == "null" || backend == "null-vulkan") {
    return new rex::graphics::vulkan::VulkanNullGraphicsSystem();
  }
#endif
#if REX_HAS_D3D12
  if (backend == "null" || backend == "null-d3d12") {
    return new rex::graphics::d3d12::D3D12NullGraphicsSystem();
  }
#endif
#if REX_HAS_D3D11
  // Experimental: only when asked for by name, never for "any".
  if (backend == "d3d11") {
    return new rex::graphics::d3d11::D3D11GraphicsSystem();
  }
#endif
#if REX_HAS_D3D12
  if (backend == "any" || backend == "d3d12") {
    return new rex::graphics::d3d12::D3D12GraphicsSystem();
  }
#endif
#if REX_HAS_VULKAN
  if (backend == "any" || backend == "vulkan") {
    return new rex::graphics::vulkan::VulkanGraphicsSystem();
  }
#endif
  REXLOG_ERROR("rexgpu-xenos: requested backend '{}' is not compiled into this plugin", backend);
  return nullptr;
}

// REXGLUE_PGO=GENERATE: this plugin's own profile, written at the app's exit.
REX_PGO_REGISTER_MODULE()
