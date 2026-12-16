/**
 * @file        graphics/native/plugin_main.cpp
 * @brief       rexgpu-native plugin entry points
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <string_view>

#include <rex/graphics/native/command_processor.h>
#include <rex/graphics/native/graphics_system.h>
#include <rex/pgo.h>
#include <rex/logging.h>
#include <rex/system/gpu_plugin.h>

extern "C" REX_GPU_PLUGIN_EXPORT uint32_t rex_gpu_abi_version(void) {
  return rex::system::kGpuPluginAbiVersion;
}

extern "C" REX_GPU_PLUGIN_EXPORT rex::system::IGraphicsSystem* rex_gpu_create(
    uint32_t abi_version, const rex::system::GpuCreateInfo* info) {
  if (abi_version != rex::system::kGpuPluginAbiVersion) {
    REXLOG_ERROR("rexgpu-native: host requested ABI {}, plugin is ABI {}", abi_version,
                 rex::system::kGpuPluginAbiVersion);
    return nullptr;
  }
  if (!info || info->struct_size < sizeof(rex::system::GpuCreateInfo)) {
    REXLOG_ERROR("rexgpu-native: invalid GpuCreateInfo");
    return nullptr;
  }
  // Always Vulkan. A title passes its graphics_backend setting on, which may
  // name an emulation backend; that is for rexgpu-xenos.
  std::string_view backend = info->backend ? info->backend : "any";
  if (backend != "any" && backend != "vulkan") {
    REXLOG_WARN("rexgpu-native: draws with Vulkan, backend '{}' is ignored", backend);
  }
  return new rex::graphics::native::NativeGraphicsSystem();
}

extern "C" REX_GPU_PLUGIN_EXPORT void rex_gpu_flush_caches(
    rex::system::IGraphicsSystem* graphics, uint32_t timeout_ms) {
  using namespace rex::graphics::native;
  if (auto* system = dynamic_cast<NativeGraphicsSystem*>(graphics)) {
    if (auto* processor = system->command_processor()) {
      static_cast<NativeCommandProcessor*>(processor)->FlushCachesBeforeExit(timeout_ms);
    }
  }
}

// REXGLUE_PGO=GENERATE: this plugin's own profile, written at the app's exit.
REX_PGO_REGISTER_MODULE()
