/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <rex/assert.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/string.h>
#include <rex/ui/vulkan/device.h>
#include <rex/ui/vulkan/frame_generation.h>
#include <rex/ui/vulkan/ngx.h>
#include <rex/ui/vulkan/xess.h>

REXCVAR_DEFINE_BOOL(vulkan_require_fragment_stores_and_atomics, true, "UI/Vulkan",
                    "Deprecated and ignored for parity; fragmentStoresAndAtomics is always "
                    "required for Vulkan GPU emulation")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(vulkan_require_vertex_pipeline_stores_and_atomics, true, "UI/Vulkan",
                    "Deprecated and ignored for parity; vertexPipelineStoresAndAtomics is always "
                    "required for Vulkan GPU emulation")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// Apple Silicon / MoltenVK does not expose geometryShader or fillModeNonSolid;
// default both to false on macOS so the device can still be selected.
REXCVAR_DEFINE_BOOL(vulkan_require_geometry_shader, !REX_PLATFORM_MAC, "UI/Vulkan",
                    "Require geometryShader support for Vulkan GPU emulation (disable to allow "
                    "fallback primitive emulation paths)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(vulkan_require_fill_mode_non_solid, !REX_PLATFORM_MAC, "UI/Vulkan",
                    "Require fillModeNonSolid support for Vulkan GPU emulation (disable to "
                    "allow fallback to solid fill for line/point polygon modes)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(vulkan_internally_synchronized_queues, false, "UI/Vulkan",
                    "With AMD FSR frame generation: create the device's queues internally "
                    "synchronized (VK_KHR_internally_synchronized_queues, where supported) instead "
                    "of routing AMD's queue calls through the renderer's queue locks. Intel XeSS SR "
                    "is then unavailable (its runtime gets queues with vkGetDeviceQueue).")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DECLARE(bool, gpu_device_lost_breadcrumbs);
REXCVAR_DECLARE(bool, gpu_device_lost_setup_breadcrumbs);

namespace rex {
namespace ui {
namespace vulkan {

template <typename Structure, VkStructureType StructureType>
struct VulkanFeatures {
  Structure supported = {StructureType};
  Structure enabled = {StructureType};

  void Link(VkPhysicalDeviceFeatures2& supported_features_2,
            VkDeviceCreateInfo& device_create_info) {
    supported.pNext = supported_features_2.pNext;
    supported_features_2.pNext = &supported;
    enabled.pNext = const_cast<void*>(device_create_info.pNext);
    device_create_info.pNext = &enabled;
  }
};

namespace {
// Feature structures: sType, pNext, then VkBool32 only. Sizes of those another
// library's chain may hold, and of the device's own (for ORing into them).
size_t FeatureStructSize(VkStructureType type) {
  switch (type) {
#define XE_UI_VULKAN_FEATURE_SIZE(type_name, structure) \
  case type_name:                                       \
    return sizeof(structure);
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, VkPhysicalDeviceVulkan11Features)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, VkPhysicalDeviceVulkan12Features)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, VkPhysicalDeviceVulkan13Features)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT,
                              VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES,
                              VkPhysicalDeviceShaderFloat16Int8Features)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR,
                              VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES,
                              VkPhysicalDeviceShaderIntegerDotProductFeatures)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES, VkPhysicalDevice8BitStorageFeatures)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES, VkPhysicalDevice16BitStorageFeatures)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES,
                              VkPhysicalDeviceSubgroupSizeControlFeatures)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES,
                              VkPhysicalDeviceScalarBlockLayoutFeatures)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES,
                              VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
                              VkPhysicalDeviceDescriptorIndexingFeatures)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
                              VkPhysicalDeviceTimelineSemaphoreFeatures)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
                              VkPhysicalDeviceBufferDeviceAddressFeatures)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES,
                              VkPhysicalDeviceSynchronization2Features)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES,
                              VkPhysicalDeviceHostQueryResetFeatures)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES,
                              VkPhysicalDeviceDynamicRenderingFeatures)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES,
                              VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR,
                              VkPhysicalDevicePortabilitySubsetFeaturesKHR)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT,
                              VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_NON_SEAMLESS_CUBE_MAP_FEATURES_EXT,
                              VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR,
                              VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT,
                              VkPhysicalDeviceCustomBorderColorFeaturesEXT)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
                              VkPhysicalDeviceRobustness2FeaturesEXT)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT,
                              VkPhysicalDeviceConditionalRenderingFeaturesEXT)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT,
                              VkPhysicalDeviceDepthBiasControlFeaturesEXT)
    XE_UI_VULKAN_FEATURE_SIZE(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR,
                              VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR)
#undef XE_UI_VULKAN_FEATURE_SIZE
    default:
      return 0;
  }
}

// Adds another library's required feature chain (Intel XeSS's) to a device's
// create info: its VkBool32s ORed into the structures already chained, or into
// their Vulkan 1.2/1.3 promotions there (a promoted structure next to its
// VkPhysicalDeviceVulkan1xFeatures is invalid), other structures copied and
// chained. Undo restores the create info (a device that fails with them).
class FeatureChainAddition {
 public:
  bool Add(const void* chain, VkPhysicalDeviceFeatures& features, VkDeviceCreateInfo& info,
           std::string& reason) {
    next_ = info.pNext;
    added_ = true;
    for (auto* s = static_cast<const VkBaseInStructure*>(chain); s; s = s->pNext) {
      if (s->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 && !FeatureStructSize(s->sType)) {
        reason = fmt::format("unknown feature structure (sType {})", uint32_t(s->sType));
        return false;
      }
    }
    for (auto* s = static_cast<const VkBaseInStructure*>(chain); s; s = s->pNext) {
      if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
        const auto& from = reinterpret_cast<const VkPhysicalDeviceFeatures2*>(s)->features;
        OrBools(&features.robustBufferAccess, &from.robustBufferAccess,
                sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32));
        continue;
      }
      if (Promote(s, info)) continue;
      if (VkBaseOutStructure* own = Find(info, s->sType)) {
        OrBools(Bools(own), Bools(s), Count(s->sType));
        continue;
      }
      const size_t size = FeatureStructSize(s->sType);
      auto& copy = copies_.emplace_back((size + sizeof(uint64_t) - 1) / sizeof(uint64_t));
      std::memcpy(copy.data(), s, size);
      auto* chained = reinterpret_cast<VkBaseOutStructure*>(copy.data());
      chained->pNext = static_cast<VkBaseOutStructure*>(const_cast<void*>(info.pNext));
      info.pNext = chained;
    }
    return true;
  }
  // Without an Add (its library's requirements unavailable): nothing to undo.
  void Undo(VkDeviceCreateInfo& info) {
    if (!added_) return;
    added_ = false;
    for (auto it = changed_.rbegin(); it != changed_.rend(); ++it) *it->first = it->second;
    changed_.clear();
    info.pNext = next_;
    copies_.clear();
  }

 private:
  static VkBaseOutStructure* Find(VkDeviceCreateInfo& info, VkStructureType type) {
    for (auto* s = static_cast<VkBaseOutStructure*>(const_cast<void*>(info.pNext)); s; s = s->pNext)
      if (s->sType == type) return s;
    return nullptr;
  }
  static VkBool32* Bools(VkBaseOutStructure* s) {
    return reinterpret_cast<VkBool32*>(reinterpret_cast<uint8_t*>(s) + sizeof(VkBaseOutStructure));
  }
  static const VkBool32* Bools(const VkBaseInStructure* s) {
    return reinterpret_cast<const VkBool32*>(reinterpret_cast<const uint8_t*>(s) +
                                             sizeof(VkBaseInStructure));
  }
  static size_t Count(VkStructureType type) {
    return (FeatureStructSize(type) - sizeof(VkBaseOutStructure)) / sizeof(VkBool32);
  }
  void Or(VkBool32& to, VkBool32 from) {
    if (from && !to) {
      changed_.emplace_back(&to, to);
      to = VK_TRUE;
    }
  }
  void OrBools(VkBool32* to, const VkBool32* from, size_t count) {
    for (size_t i = 0; i < count; ++i) Or(to[i], from[i]);
  }
  // Into VkPhysicalDeviceVulkan12/13Features when the device chains them.
  bool Promote(const VkBaseInStructure* s, VkDeviceCreateInfo& info) {
    auto* v12 = reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(
        Find(info, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES));
    auto* v13 = reinterpret_cast<VkPhysicalDeviceVulkan13Features*>(
        Find(info, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES));
    switch (s->sType) {
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES: {
        if (!v12) return false;
        const auto* f = reinterpret_cast<const VkPhysicalDeviceShaderFloat16Int8Features*>(s);
        Or(v12->shaderFloat16, f->shaderFloat16);
        Or(v12->shaderInt8, f->shaderInt8);
        return true;
      }
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES: {
        if (!v12) return false;
        const auto* f = reinterpret_cast<const VkPhysicalDevice8BitStorageFeatures*>(s);
        Or(v12->storageBuffer8BitAccess, f->storageBuffer8BitAccess);
        Or(v12->uniformAndStorageBuffer8BitAccess, f->uniformAndStorageBuffer8BitAccess);
        Or(v12->storagePushConstant8, f->storagePushConstant8);
        return true;
      }
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES: {
        if (!v12) return false;
        Or(v12->scalarBlockLayout,
           reinterpret_cast<const VkPhysicalDeviceScalarBlockLayoutFeatures*>(s)->scalarBlockLayout);
        return true;
      }
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES: {
        if (!v13) return false;
        Or(v13->shaderIntegerDotProduct,
           reinterpret_cast<const VkPhysicalDeviceShaderIntegerDotProductFeatures*>(s)
               ->shaderIntegerDotProduct);
        return true;
      }
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES: {
        if (!v13) return false;
        const auto* f = reinterpret_cast<const VkPhysicalDeviceSubgroupSizeControlFeatures*>(s);
        Or(v13->subgroupSizeControl, f->subgroupSizeControl);
        Or(v13->computeFullSubgroups, f->computeFullSubgroups);
        return true;
      }
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES: {
        if (!v12) return false;
        Or(v12->timelineSemaphore,
           reinterpret_cast<const VkPhysicalDeviceTimelineSemaphoreFeatures*>(s)->timelineSemaphore);
        return true;
      }
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES: {
        if (!v12) return false;
        const auto* f = reinterpret_cast<const VkPhysicalDeviceBufferDeviceAddressFeatures*>(s);
        Or(v12->bufferDeviceAddress, f->bufferDeviceAddress);
        Or(v12->bufferDeviceAddressCaptureReplay, f->bufferDeviceAddressCaptureReplay);
        Or(v12->bufferDeviceAddressMultiDevice, f->bufferDeviceAddressMultiDevice);
        return true;
      }
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES: {
        if (!v13) return false;
        Or(v13->synchronization2,
           reinterpret_cast<const VkPhysicalDeviceSynchronization2Features*>(s)->synchronization2);
        return true;
      }
      default:
        return false;
    }
  }

  const void* next_ = nullptr;
  bool added_ = false;
  std::vector<std::pair<VkBool32*, VkBool32>> changed_;
  std::vector<std::vector<uint64_t>> copies_;
};
}  // namespace

std::unique_ptr<VulkanDevice> VulkanDevice::CreateIfSupported(
    const VulkanInstance* const vulkan_instance, const VkPhysicalDevice physical_device,
    const bool with_gpu_emulation, const bool with_swapchain) {
  assert_not_null(vulkan_instance);
  assert_not_null(physical_device);

  const VulkanInstance::Functions& ifn = vulkan_instance->functions();

  // Get supported Vulkan 1.0 properties and features.

  VkPhysicalDeviceProperties properties = {};
  ifn.vkGetPhysicalDeviceProperties(physical_device, &properties);

  // From the VkApplicationInfo specification:
  //
  // "The Khronos validation layers will treat apiVersion as the highest API
  // version the application targets, and will validate API usage against the
  // minimum of that version and the implementation version (instance or device,
  // depending on context). If an application tries to use functionality from a
  // greater version than this, a validation error will be triggered."
  //
  // "Vulkan 1.0 implementations were required to return
  // VK_ERROR_INCOMPATIBLE_DRIVER if apiVersion was larger than 1.0."
  //
  // Make sure that all usages of the API version receive the highest minor
  // version that has been tested.
  // Libraries such as the Vulkan Memory Allocator also may expect a minor
  // version that is known to them.
  const uint32_t unclamped_api_version = properties.apiVersion;
  const uint32_t clamped_api_minor_version =
      std::min(VK_MAKE_API_VERSION(VK_API_VERSION_VARIANT(unclamped_api_version),
                                   VK_API_VERSION_MAJOR(unclamped_api_version),
                                   VK_API_VERSION_MINOR(unclamped_api_version), 0),
               vulkan_instance->api_version() >= VK_MAKE_API_VERSION(0, 1, 1, 0)
                   ? kHighestUsedApiMinorVersion
                   : VK_MAKE_API_VERSION(0, 1, 0, 0));
  properties.apiVersion = VK_MAKE_API_VERSION(VK_API_VERSION_VARIANT(clamped_api_minor_version),
                                              VK_API_VERSION_MAJOR(clamped_api_minor_version),
                                              VK_API_VERSION_MINOR(clamped_api_minor_version),
                                              VK_API_VERSION_PATCH(unclamped_api_version));

  VkPhysicalDeviceFeatures supported_features = {};
  ifn.vkGetPhysicalDeviceFeatures(physical_device, &supported_features);

  if (with_gpu_emulation) {
    if (!supported_features.independentBlend) {
      // Not trivial to work around:
      // - Affects not only the blend equation, but also the color write mask.
      // - Can't reuse the blend state of the first attachment for all because
      //   some attachments may have a format that doesn't support blending.
      // - Not possible to split the draw into per-attachment draws because of
      //   depth / stencil.
      // Not supported only on the proprietary driver for the Qualcomm
      // Adreno 4xx, where the driver is largely experimental and doesn't expose
      // a lot of the functionality available in the hardware.
      REXLOG_WARN(
          "Vulkan device '{}' doesn't support the independentBlend feature "
          "required for GPU emulation",
          properties.deviceName);
      return nullptr;
    }
    if (!supported_features.fragmentStoresAndAtomics) {
      REXLOG_WARN(
          "Vulkan device '{}' doesn't support fragmentStoresAndAtomics, which "
          "is required for Vulkan GPU emulation parity",
          properties.deviceName);
      return nullptr;
    }
    if (!supported_features.vertexPipelineStoresAndAtomics) {
      REXLOG_WARN(
          "Vulkan device '{}' doesn't support vertexPipelineStoresAndAtomics, which "
          "is required for Vulkan GPU emulation parity",
          properties.deviceName);
      return nullptr;
    }
    if (REXCVAR_GET(vulkan_require_geometry_shader) && !supported_features.geometryShader) {
      REXLOG_WARN(
          "Vulkan device '{}' doesn't support geometryShader, but "
          "vulkan_require_geometry_shader=true",
          properties.deviceName);
      return nullptr;
    }
    if (REXCVAR_GET(vulkan_require_fill_mode_non_solid) && !supported_features.fillModeNonSolid) {
      REXLOG_WARN(
          "Vulkan device '{}' doesn't support fillModeNonSolid, but "
          "vulkan_require_fill_mode_non_solid=true",
          properties.deviceName);
      return nullptr;
    }
  }

  // Enable needed extensions.

  std::unique_ptr<VulkanDevice> device(new VulkanDevice(vulkan_instance, physical_device));

  const bool get_physical_device_properties2_supported =
      vulkan_instance->extensions().ext_1_1_KHR_get_physical_device_properties2;

  // Name pointers from `requested_extensions` will be used in the enabled
  // extensions vector.
  std::unordered_map<std::string, bool*> requested_extensions;

  const auto request_promoted_extension = [&](const char* const name, uint32_t const major,
                                              uint32_t const minor, bool* const supported_ptr) {
    assert_not_null(supported_ptr);
    if (properties.apiVersion >= VK_MAKE_API_VERSION(0, major, minor, 0)) {
      *supported_ptr = true;
    } else {
      requested_extensions.emplace(name, supported_ptr);
    }
  };

#define XE_UI_VULKAN_STRUCT_EXTENSION(name) \
  requested_extensions.emplace("VK_" #name, &device->extensions_.ext_##name);
#define XE_UI_VULKAN_LOCAL_EXTENSION(name) requested_extensions.emplace("VK_" #name, &ext_##name);
#define XE_UI_VULKAN_STRUCT_PROMOTED_EXTENSION(name, major, minor) \
  request_promoted_extension("VK_" #name, major, minor,            \
                             &device->extensions_.ext_##major##_##minor##_##name);
#define XE_UI_VULKAN_LOCAL_PROMOTED_EXTENSION(name, major, minor) \
  request_promoted_extension("VK_" #name, major, minor, &ext_##major##_##minor##_##name);

  bool ext_KHR_portability_subset = false;
  bool ext_1_2_KHR_driver_properties = false;
  if (get_physical_device_properties2_supported) {
    // #164. Must be enabled according to the specification if the physical
    // device is a portability subset one.
    XE_UI_VULKAN_LOCAL_EXTENSION(KHR_portability_subset)
    // #197
    XE_UI_VULKAN_LOCAL_PROMOTED_EXTENSION(KHR_driver_properties, 1, 2)
  }

  // Used by the Vulkan Memory Allocator and potentially by Xenia.
  // #128.
  XE_UI_VULKAN_STRUCT_PROMOTED_EXTENSION(KHR_dedicated_allocation, 1, 1)
  // #147. Also must be enabled for VK_KHR_dedicated_allocation and
  // VK_KHR_sampler_ycbcr_conversion.
  XE_UI_VULKAN_STRUCT_PROMOTED_EXTENSION(KHR_get_memory_requirements2, 1, 1)
  // #158. Also must be enabled for VK_KHR_sampler_ycbcr_conversion.
  XE_UI_VULKAN_STRUCT_PROMOTED_EXTENSION(KHR_bind_memory2, 1, 1)
  if (get_physical_device_properties2_supported) {
    // #238.
    XE_UI_VULKAN_STRUCT_EXTENSION(EXT_memory_budget)
  }
  if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0)) {
    // #414.
    XE_UI_VULKAN_STRUCT_PROMOTED_EXTENSION(KHR_maintenance4, 1, 3)
    // #55.
    XE_UI_VULKAN_STRUCT_PROMOTED_EXTENSION(KHR_dynamic_rendering, 1, 3)
  }

  bool ext_EXT_present_mode_fifo_latest_ready = false;
  bool ext_KHR_present_mode_fifo_latest_ready = false;
  bool ext_KHR_internally_synchronized_queues = false;
  if (with_swapchain) {
    // #2.
    XE_UI_VULKAN_STRUCT_EXTENSION(KHR_swapchain)
    if (get_physical_device_properties2_supported) {
      // #362 (the KHR one is its promotion, with the same feature structure and
      // present mode value): FIFO that shows the newest queued image instead of
      // every one.
      XE_UI_VULKAN_LOCAL_EXTENSION(EXT_present_mode_fifo_latest_ready)
      XE_UI_VULKAN_LOCAL_EXTENSION(KHR_present_mode_fifo_latest_ready)
      if (VulkanFrameGeneration::Requested() && REXCVAR_GET(vulkan_internally_synchronized_queues)) {
        XE_UI_VULKAN_LOCAL_EXTENSION(KHR_internally_synchronized_queues)
      }
    }
#if REX_PLATFORM_WIN32
    // #256. Windows-only extension to control fullscreen exclusive behavior.
    // Used to prevent HDR state corruption during fullscreen transitions.
    // Requires the instance extensions VK_KHR_get_surface_capabilities2 and
    // VK_KHR_get_physical_device_properties2.
    if (get_physical_device_properties2_supported &&
        vulkan_instance->extensions().ext_KHR_get_surface_capabilities2) {
      XE_UI_VULKAN_STRUCT_EXTENSION(EXT_full_screen_exclusive)
    }
#endif
  }

  if (with_gpu_emulation) {
    if (REXCVAR_GET(gpu_device_lost_breadcrumbs)) {
      XE_UI_VULKAN_STRUCT_EXTENSION(AMD_buffer_marker)
      XE_UI_VULKAN_STRUCT_EXTENSION(NV_device_diagnostic_checkpoints)
    }
  }

  bool ext_1_2_KHR_sampler_mirror_clamp_to_edge = false;
  bool ext_1_2_EXT_host_query_reset = false;
  bool ext_1_1_KHR_maintenance1 = false;
  bool ext_1_2_KHR_shader_float_controls = false;
  bool ext_EXT_fragment_shader_interlock = false;
  bool ext_1_3_EXT_shader_demote_to_helper_invocation = false;
  bool ext_1_3_KHR_dynamic_rendering = false;
  bool ext_EXT_non_seamless_cube_map = false;
  bool ext_KHR_fragment_shader_barycentric = false;
  bool ext_NV_fragment_shader_barycentric = false;
  bool ext_KHR_compute_shader_derivatives = false;
  bool ext_NV_compute_shader_derivatives = false;
  if (with_gpu_emulation) {
    // #15.
    XE_UI_VULKAN_LOCAL_PROMOTED_EXTENSION(KHR_sampler_mirror_clamp_to_edge, 1, 2)
    // #70. Must be enabled for VK_KHR_sampler_ycbcr_conversion.
    XE_UI_VULKAN_LOCAL_PROMOTED_EXTENSION(KHR_maintenance1, 1, 1)
    // #141.
    XE_UI_VULKAN_STRUCT_EXTENSION(EXT_shader_stencil_export)
    // #148.
    XE_UI_VULKAN_STRUCT_PROMOTED_EXTENSION(KHR_image_format_list, 1, 2)
    if (get_physical_device_properties2_supported) {
      // #144.
      XE_UI_VULKAN_STRUCT_EXTENSION(EXT_sample_locations)
      // #157.
      XE_UI_VULKAN_STRUCT_PROMOTED_EXTENSION(KHR_sampler_ycbcr_conversion, 1, 1)
      // #198. Also must be enabled for VK_KHR_spirv_1_4.
      XE_UI_VULKAN_LOCAL_PROMOTED_EXTENSION(KHR_shader_float_controls, 1, 2)
      XE_UI_VULKAN_LOCAL_PROMOTED_EXTENSION(EXT_host_query_reset, 1, 2)
      // #82.
      XE_UI_VULKAN_STRUCT_EXTENSION(EXT_conditional_rendering)
      // #284.
      XE_UI_VULKAN_STRUCT_EXTENSION(EXT_depth_bias_control)
      // #81. Descriptor sets written into the command buffer (the native
      // renderer's pixel shader textures).
      XE_UI_VULKAN_STRUCT_EXTENSION(KHR_push_descriptor)
      // #252.
      XE_UI_VULKAN_LOCAL_EXTENSION(EXT_fragment_shader_interlock)
      // #55.
      XE_UI_VULKAN_LOCAL_PROMOTED_EXTENSION(KHR_dynamic_rendering, 1, 3)
      // #277.
      XE_UI_VULKAN_LOCAL_PROMOTED_EXTENSION(EXT_shader_demote_to_helper_invocation, 1, 3)
      // #423.
      XE_UI_VULKAN_LOCAL_EXTENSION(EXT_non_seamless_cube_map)
      // #323 (KHR) / #204 (NV). Barycentric coordinates for precise
      // interpolation.
      XE_UI_VULKAN_LOCAL_EXTENSION(KHR_fragment_shader_barycentric)
      XE_UI_VULKAN_LOCAL_EXTENSION(NV_fragment_shader_barycentric)
      // Runtime FSR shaders use compute derivatives. Enable the advertised
      // extension and features before a provider is loaded or hot-switched.
      XE_UI_VULKAN_LOCAL_EXTENSION(KHR_compute_shader_derivatives)
      XE_UI_VULKAN_LOCAL_EXTENSION(NV_compute_shader_derivatives)
      // Required for non-black YCbCr border color parity with D3D12.
      XE_UI_VULKAN_STRUCT_EXTENSION(EXT_custom_border_color)
      // Required for true null descriptors in bindless texture bindings.
      XE_UI_VULKAN_STRUCT_EXTENSION(EXT_robustness2)
    }
    if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0)) {
      // #237.
      XE_UI_VULKAN_STRUCT_PROMOTED_EXTENSION(KHR_spirv_1_4, 1, 2)
    }
  }

#undef XE_UI_VULKAN_STRUCT_EXTENSION
#undef XE_UI_VULKAN_LOCAL_EXTENSION
#undef XE_UI_VULKAN_STRUCT_PROMOTED_EXTENSION
#undef XE_UI_VULKAN_LOCAL_PROMOTED_EXTENSION

  std::vector<const char*> enabled_extensions;
  {
    uint32_t supported_extension_count = 0;
    const VkResult get_supported_extension_count_result = ifn.vkEnumerateDeviceExtensionProperties(
        physical_device, nullptr, &supported_extension_count, nullptr);
    if (get_supported_extension_count_result != VK_SUCCESS &&
        get_supported_extension_count_result != VK_INCOMPLETE) {
      REXLOG_WARN("Failed to get the Vulkan device '{}' extension count", properties.deviceName);
      return nullptr;
    }
    if (supported_extension_count) {
      std::vector<VkExtensionProperties> supported_extensions(supported_extension_count);
      if (ifn.vkEnumerateDeviceExtensionProperties(physical_device, nullptr,
                                                   &supported_extension_count,
                                                   supported_extensions.data()) != VK_SUCCESS) {
        REXLOG_WARN("Failed to get the Vulkan device '{}' extensions", properties.deviceName);
        return nullptr;
      }
      assert_true(supported_extension_count == supported_extensions.size());
      for (const VkExtensionProperties& supported_extension : supported_extensions) {
        const auto requested_extension_it =
            requested_extensions.find(supported_extension.extensionName);
        if (requested_extension_it == requested_extensions.cend()) {
          continue;
        }
        assert_not_null(requested_extension_it->second);
        if (!*requested_extension_it->second) {
          enabled_extensions.emplace_back(requested_extension_it->first.c_str());
          *requested_extension_it->second = true;
        }
      }
    }
  }

  if (with_swapchain && !device->extensions_.ext_KHR_swapchain) {
    REXLOG_WARN("Vulkan device '{}' doesn't support swapchains", properties.deviceName);
    return nullptr;
  }

  VkDeviceCreateInfo device_create_info = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};

  device_create_info.enabledExtensionCount = uint32_t(enabled_extensions.size());
  device_create_info.ppEnabledExtensionNames = enabled_extensions.data();

  // Get supported Vulkan 1.1+ and extension properties and features.
  //
  // The property and feature structures are initialized to zero or to the
  // minimum / maximum requirements for the simplicity of handling unavailable
  // VK_KHR_get_physical_device_properties2.

  VkPhysicalDeviceProperties2 properties_2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};

  VkPhysicalDeviceFeatures2 supported_features_2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};

  VulkanFeatures<VkPhysicalDeviceVulkan12Features,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES>
      features_1_2;
  VulkanFeatures<VkPhysicalDeviceHostQueryResetFeatures,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES>
      features_EXT_host_query_reset;
  VulkanFeatures<VkPhysicalDeviceVulkan13Features,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES>
      features_1_3;
  VulkanFeatures<VkPhysicalDeviceInternallySynchronizedQueuesFeaturesKHR,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INTERNALLY_SYNCHRONIZED_QUEUES_FEATURES_KHR>
      features_KHR_internally_synchronized_queues;
  // KHR and NV have the same structure type; chain it only once.
  VulkanFeatures<VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR>
      features_compute_shader_derivatives;
  VulkanFeatures<VkPhysicalDevicePortabilitySubsetFeaturesKHR,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR>
      features_KHR_portability_subset;
  VkPhysicalDeviceDriverPropertiesKHR properties_1_2_KHR_driver_properties = {
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
  VkPhysicalDeviceSubgroupProperties properties_1_1_subgroup = {
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
  VkPhysicalDeviceSampleLocationsPropertiesEXT properties_EXT_sample_locations = {
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT};
  VkPhysicalDeviceFloatControlsProperties properties_1_2_KHR_shader_float_controls = {
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES};
  VulkanFeatures<VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT>
      features_EXT_fragment_shader_interlock;
  VulkanFeatures<VkPhysicalDeviceDynamicRenderingFeaturesKHR,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR>
      features_1_3_KHR_dynamic_rendering;
  VulkanFeatures<VkPhysicalDeviceShaderDemoteToHelperInvocationFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES_EXT>
      features_1_3_EXT_shader_demote_to_helper_invocation;
  VulkanFeatures<VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_NON_SEAMLESS_CUBE_MAP_FEATURES_EXT>
      features_EXT_non_seamless_cube_map;
  // KHR and NV share the feature structure type.
  VulkanFeatures<VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR>
      features_KHR_fragment_shader_barycentric;
  VulkanFeatures<VkPhysicalDeviceCustomBorderColorFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT>
      features_EXT_custom_border_color;
  VkPhysicalDeviceCustomBorderColorPropertiesEXT properties_EXT_custom_border_color = {
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
  VkPhysicalDevicePushDescriptorPropertiesKHR properties_KHR_push_descriptor = {
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR};
  VulkanFeatures<VkPhysicalDeviceRobustness2FeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT>
      features_EXT_robustness2;
  VulkanFeatures<VkPhysicalDeviceConditionalRenderingFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT>
      features_EXT_conditional_rendering;
  VulkanFeatures<VkPhysicalDeviceDepthBiasControlFeaturesEXT,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT>
      features_EXT_depth_bias_control;
  VulkanFeatures<VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR>
      features_KHR_present_mode_fifo_latest_ready;

  if (get_physical_device_properties2_supported) {
    if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 2, 0)) {
      features_1_2.Link(supported_features_2, device_create_info);
    } else if (ext_1_2_EXT_host_query_reset) {
      features_EXT_host_query_reset.Link(supported_features_2, device_create_info);
    }
    if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 3, 0)) {
      features_1_3.Link(supported_features_2, device_create_info);
    } else {
      if (ext_1_3_KHR_dynamic_rendering) {
        features_1_3_KHR_dynamic_rendering.Link(supported_features_2, device_create_info);
      }
      if (ext_1_3_EXT_shader_demote_to_helper_invocation) {
        features_1_3_EXT_shader_demote_to_helper_invocation.Link(supported_features_2,
                                                                 device_create_info);
      }
    }
    if (ext_KHR_portability_subset) {
      features_KHR_portability_subset.Link(supported_features_2, device_create_info);
    }
    if (ext_KHR_compute_shader_derivatives || ext_NV_compute_shader_derivatives) {
      features_compute_shader_derivatives.Link(supported_features_2, device_create_info);
    }
    if (ext_1_2_KHR_driver_properties) {
      properties_1_2_KHR_driver_properties.pNext = properties_2.pNext;
      properties_2.pNext = &properties_1_2_KHR_driver_properties;
    }
    if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0)) {
      properties_1_1_subgroup.pNext = properties_2.pNext;
      properties_2.pNext = &properties_1_1_subgroup;
    }
    if (ext_1_2_KHR_shader_float_controls) {
      properties_1_2_KHR_shader_float_controls.pNext = properties_2.pNext;
      properties_2.pNext = &properties_1_2_KHR_shader_float_controls;
    }
    if (device->extensions_.ext_EXT_sample_locations) {
      properties_EXT_sample_locations.pNext = properties_2.pNext;
      properties_2.pNext = &properties_EXT_sample_locations;
    }
    if (ext_EXT_fragment_shader_interlock) {
      features_EXT_fragment_shader_interlock.Link(supported_features_2, device_create_info);
    }
    if (ext_EXT_non_seamless_cube_map) {
      features_EXT_non_seamless_cube_map.Link(supported_features_2, device_create_info);
    }
    if (ext_KHR_fragment_shader_barycentric || ext_NV_fragment_shader_barycentric) {
      features_KHR_fragment_shader_barycentric.Link(supported_features_2, device_create_info);
    }
    if (device->extensions_.ext_EXT_custom_border_color) {
      features_EXT_custom_border_color.Link(supported_features_2, device_create_info);
      properties_EXT_custom_border_color.pNext = properties_2.pNext;
      properties_2.pNext = &properties_EXT_custom_border_color;
    }
    if (device->extensions_.ext_EXT_robustness2) {
      features_EXT_robustness2.Link(supported_features_2, device_create_info);
    }
    if (device->extensions_.ext_KHR_push_descriptor) {
      properties_KHR_push_descriptor.pNext = properties_2.pNext;
      properties_2.pNext = &properties_KHR_push_descriptor;
    }
    if (device->extensions_.ext_EXT_conditional_rendering) {
      features_EXT_conditional_rendering.Link(supported_features_2, device_create_info);
    }
    if (device->extensions_.ext_EXT_depth_bias_control) {
      features_EXT_depth_bias_control.Link(supported_features_2, device_create_info);
    }
    if (ext_EXT_present_mode_fifo_latest_ready || ext_KHR_present_mode_fifo_latest_ready) {
      features_KHR_present_mode_fifo_latest_ready.Link(supported_features_2, device_create_info);
    }
    if (ext_KHR_internally_synchronized_queues) {
      features_KHR_internally_synchronized_queues.Link(supported_features_2, device_create_info);
    }
    ifn.vkGetPhysicalDeviceProperties2(physical_device, &properties_2);
    ifn.vkGetPhysicalDeviceFeatures2(physical_device, &supported_features_2);
  }

  uint32_t queue_family_count = 0;
  ifn.vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &queue_family_count, nullptr);
  std::vector<VkQueueFamilyProperties> queue_families(queue_family_count);
  ifn.vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &queue_family_count,
                                               queue_families.data());

  device->queue_families_.resize(queue_family_count);

  uint32_t first_queue_family_graphics_compute_sparse_binding = UINT32_MAX;
  uint32_t first_queue_family_graphics_compute = UINT32_MAX;
  uint32_t first_queue_family_sparse_binding = UINT32_MAX;
  bool has_presentation_queue_family = false;

  for (uint32_t queue_family_index = 0; queue_family_index < queue_family_count;
       ++queue_family_index) {
    QueueFamily& queue_family = device->queue_families_[queue_family_index];
    const VkQueueFamilyProperties& queue_family_properties = queue_families[queue_family_index];
    queue_family.queue_flags = queue_family_properties.queueFlags;

    const VkQueueFlags queue_unsupported_flags = ~queue_family_properties.queueFlags;

    if (!(queue_unsupported_flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))) {
      first_queue_family_graphics_compute =
          std::min(queue_family_index, first_queue_family_graphics_compute);
    }

    if (with_gpu_emulation && supported_features.sparseBinding &&
        !(queue_unsupported_flags & VK_QUEUE_SPARSE_BINDING_BIT)) {
      first_queue_family_sparse_binding =
          std::min(queue_family_index, first_queue_family_sparse_binding);
      if (!(queue_unsupported_flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))) {
        first_queue_family_graphics_compute_sparse_binding =
            std::min(queue_family_index, first_queue_family_graphics_compute_sparse_binding);
      }
    }

    if (with_swapchain) {
#if REX_PLATFORM_WIN32
      queue_family.may_support_presentation =
          vulkan_instance->extensions().ext_KHR_win32_surface &&
          ifn.vkGetPhysicalDeviceWin32PresentationSupportKHR(physical_device, queue_family_index);
#else
      queue_family.may_support_presentation = true;
#endif
      if (queue_family.may_support_presentation) {
        queue_family.queues.resize(std::max(size_t(1), queue_family.queues.size()));
        has_presentation_queue_family = true;
      }
    }
  }

  if (first_queue_family_graphics_compute == UINT32_MAX) {
    // Not valid according to the Vulkan specification, but for safety.
    REXLOG_WARN(
        "Vulkan device '{}' doesn't provide a graphics and compute queue "
        "family",
        properties.deviceName);
    return nullptr;
  }

  if (with_swapchain && !has_presentation_queue_family) {
    REXLOG_WARN(
        "Vulkan device '{}' doesn't provide a queue family that supports "
        "presentation",
        properties.deviceName);
    return nullptr;
  }

  // Get the queues to create.

  if (first_queue_family_sparse_binding == UINT32_MAX) {
    // Not valid not to provide a sparse binding queue if the sparseBinding
    // feature is supported according to the Vulkan specification, but for
    // safety and simplicity.
    supported_features.sparseBinding = VK_FALSE;
  }
  if (!supported_features.sparseBinding) {
    supported_features.sparseResidencyBuffer = VK_FALSE;
    supported_features.sparseResidencyImage2D = VK_FALSE;
    supported_features.sparseResidencyImage3D = VK_FALSE;
    supported_features.sparseResidency2Samples = VK_FALSE;
    supported_features.sparseResidency4Samples = VK_FALSE;
    supported_features.sparseResidency8Samples = VK_FALSE;
    supported_features.sparseResidency16Samples = VK_FALSE;
    supported_features.sparseResidencyAliased = VK_FALSE;
  }

  // Prefer using one queue for everything whenever possible for simplicity.
  // TODO(Triang3l): Research if separate queues for purposes like composition,
  // swapchain image presentation, and sparse binding, may be beneficial.

  if (first_queue_family_graphics_compute_sparse_binding != UINT32_MAX) {
    device->queue_family_graphics_compute_ = first_queue_family_graphics_compute_sparse_binding;
    device->queue_family_sparse_binding_ = first_queue_family_graphics_compute_sparse_binding;
  } else {
    device->queue_family_graphics_compute_ = first_queue_family_graphics_compute;
    device->queue_family_sparse_binding_ = first_queue_family_sparse_binding;
  }

  device->queue_families_[device->queue_family_graphics_compute_].queues.resize(std::max(
      size_t(1), device->queue_families_[device->queue_family_graphics_compute_].queues.size()));
  if (device->queue_family_sparse_binding_ != UINT32_MAX) {
    device->queue_families_[device->queue_family_sparse_binding_].queues.resize(std::max(
        size_t(1), device->queue_families_[device->queue_family_sparse_binding_].queues.size()));
  }
  // AMD FSR frame generation's swapchain presents, acquires images and
  // generates (async compute) on queues of its own (frame_generation.h): more
  // queues where the family has them. Nothing else submits to them.
  if (with_swapchain && VulkanFrameGeneration::Requested()) {
    for (uint32_t queue_family_index = 0; queue_family_index < queue_family_count;
         ++queue_family_index) {
      QueueFamily& queue_family = device->queue_families_[queue_family_index];
      const size_t wanted = queue_family_index == device->queue_family_graphics_compute_ ? 4
                            : queue_family.may_support_presentation                    ? 2
                                                                                       : 1;
      queue_family.queues.resize(std::max(
          queue_family.queues.size(),
          std::min(wanted, size_t(queue_families[queue_family_index].queueCount))));
    }
  }

  size_t max_enabled_queues_per_family = 0;
  for (const QueueFamily& queue_family : device->queue_families_) {
    max_enabled_queues_per_family =
        std::max(queue_family.queues.size(), max_enabled_queues_per_family);
  }
  const std::vector<float> queue_priorities(max_enabled_queues_per_family, 1.0f);
  // Opt-in (vulkan_internally_synchronized_queues): by default AMD's queue
  // calls take the queues' locks (VulkanFrameGeneration), as ours do.
  const bool internally_synchronized_queues =
      ext_KHR_internally_synchronized_queues &&
      features_KHR_internally_synchronized_queues.supported.internallySynchronizedQueues;
  std::vector<VkDeviceQueueCreateInfo> queue_create_infos;
  for (size_t queue_family_index = 0; queue_family_index < device->queue_families_.size();
       ++queue_family_index) {
    const QueueFamily& queue_family = device->queue_families_[queue_family_index];
    if (queue_family.queues.empty()) {
      continue;
    }
    VkDeviceQueueCreateInfo& queue_create_info = queue_create_infos.emplace_back();
    queue_create_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue_create_info.pNext = nullptr;
    queue_create_info.flags = internally_synchronized_queues
                                  ? VK_DEVICE_QUEUE_CREATE_INTERNALLY_SYNCHRONIZED_BIT_KHR
                                  : 0;
    queue_create_info.queueFamilyIndex = uint32_t(queue_family_index);
    queue_create_info.queueCount = uint32_t(queue_family.queues.size());
    queue_create_info.pQueuePriorities = queue_priorities.data();
  }
  device_create_info.queueCreateInfoCount = uint32_t(queue_create_infos.size());
  device_create_info.pQueueCreateInfos = queue_create_infos.data();

  // Enable needed features and copy the properties.
  //
  // Enabling only actually used features because drivers may take more optimal
  // paths when certain features are disabled. Also, in VK_EXT_shader_object,
  // the state that the application must set for the draw depends on which
  // features are enabled.

  device->properties_.apiVersion = properties.apiVersion;
  device->properties_.driverVersion = properties.driverVersion;
  device->properties_.vendorID = properties.vendorID;
  device->properties_.deviceID = properties.deviceID;
  rex::string::copy_truncating(device->properties_.deviceName, properties.deviceName,
                               sizeof(device->properties_.deviceName));

  REXLOG_INFO(
      "Vulkan device '{}': API {}.{}.{} ({}.{} used), vendor 0x{:04X}, device "
      "0x{:04X}, driver version 0x{:X}",
      properties.deviceName, VK_VERSION_MAJOR(unclamped_api_version),
      VK_VERSION_MINOR(unclamped_api_version), VK_VERSION_PATCH(properties.apiVersion),
      VK_VERSION_MAJOR(properties.apiVersion), VK_VERSION_MINOR(properties.apiVersion),
      properties.vendorID, properties.deviceID, properties.driverVersion);

  REXLOG_INFO("Enabled Vulkan device extensions:");
  for (uint32_t enabled_extension_index = 0;
       enabled_extension_index < device_create_info.enabledExtensionCount;
       ++enabled_extension_index) {
    REXLOG_INFO("* {}", device_create_info.ppEnabledExtensionNames[enabled_extension_index]);
  }

  REXLOG_INFO("Vulkan device properties and enabled features:");

  VkPhysicalDeviceFeatures enabled_features = {};
  device_create_info.pEnabledFeatures = &enabled_features;

#define XE_UI_VULKAN_LIMIT(name)                     \
  device->properties_.name = properties.limits.name; \
  REXLOG_INFO("* " #name ": {}", properties.limits.name);
#define XE_UI_VULKAN_ENUM_LIMIT(name, type)          \
  device->properties_.name = properties.limits.name; \
  REXLOG_INFO("* " #name ": {}", vk::to_string(vk::type(properties.limits.name)));
#define XE_UI_VULKAN_FEATURE(name)                    \
  enabled_features.name = supported_features.name;    \
  device->properties_.name = supported_features.name; \
  if (supported_features.name) {                      \
    REXLOG_INFO("* " #name);                          \
  }
#define XE_UI_VULKAN_PROPERTY_2(structure, name) \
  device->properties_.name = structure.name;     \
  REXLOG_INFO("* " #name ": {}", structure.name);
#define XE_UI_VULKAN_ENUM_PROPERTY_2(structure, name, type) \
  device->properties_.name = structure.name;                \
  REXLOG_INFO("* " #name ": {}", vk::to_string(vk::type(structure.name)));
#define XE_UI_VULKAN_FEATURE_2(structure, name)        \
  structure.enabled.name = structure.supported.name;   \
  device->properties_.name = structure.supported.name; \
  if (structure.supported.name) {                      \
    REXLOG_INFO("* " #name);                           \
  }
#define XE_UI_VULKAN_FEATURE_IMPLIED(name) \
  device->properties_.name = true;         \
  REXLOG_INFO("* " #name);

  if (ext_1_2_KHR_driver_properties) {
    XE_UI_VULKAN_ENUM_PROPERTY_2(properties_1_2_KHR_driver_properties, driverID, DriverId);
    REXLOG_INFO("* driverName: {}", properties_1_2_KHR_driver_properties.driverName);
    if (properties_1_2_KHR_driver_properties.driverInfo[0]) {
      REXLOG_INFO("* driverInfo: {}", properties_1_2_KHR_driver_properties.driverInfo);
    }
    REXLOG_INFO("* conformanceVersion: {}.{}.{}.{}",
                properties_1_2_KHR_driver_properties.conformanceVersion.major,
                properties_1_2_KHR_driver_properties.conformanceVersion.minor,
                properties_1_2_KHR_driver_properties.conformanceVersion.subminor,
                properties_1_2_KHR_driver_properties.conformanceVersion.patch);
  }

  XE_UI_VULKAN_LIMIT(maxImageDimension2D)
  XE_UI_VULKAN_LIMIT(maxImageDimension3D)
  XE_UI_VULKAN_LIMIT(maxImageDimensionCube)
  XE_UI_VULKAN_LIMIT(maxImageArrayLayers)
  XE_UI_VULKAN_LIMIT(maxStorageBufferRange)
  XE_UI_VULKAN_LIMIT(maxSamplerAllocationCount)
  XE_UI_VULKAN_LIMIT(maxPerStageDescriptorSamplers)
  XE_UI_VULKAN_LIMIT(maxPerStageDescriptorStorageBuffers)
  XE_UI_VULKAN_LIMIT(maxPerStageDescriptorSampledImages)
  XE_UI_VULKAN_LIMIT(maxPerStageResources)
  XE_UI_VULKAN_LIMIT(maxVertexOutputComponents)
  XE_UI_VULKAN_LIMIT(maxTessellationEvaluationOutputComponents)
  XE_UI_VULKAN_LIMIT(maxGeometryInputComponents)
  XE_UI_VULKAN_LIMIT(maxGeometryOutputComponents)
  XE_UI_VULKAN_LIMIT(maxFragmentInputComponents)
  XE_UI_VULKAN_LIMIT(maxFragmentCombinedOutputResources)
  XE_UI_VULKAN_LIMIT(maxSamplerAnisotropy)
  XE_UI_VULKAN_LIMIT(maxViewportDimensions[0])
  XE_UI_VULKAN_LIMIT(maxViewportDimensions[1])
  XE_UI_VULKAN_LIMIT(minUniformBufferOffsetAlignment)
  XE_UI_VULKAN_LIMIT(minStorageBufferOffsetAlignment)
  XE_UI_VULKAN_LIMIT(maxFramebufferWidth)
  XE_UI_VULKAN_LIMIT(maxFramebufferHeight)
  XE_UI_VULKAN_ENUM_LIMIT(framebufferColorSampleCounts, SampleCountFlags)
  XE_UI_VULKAN_ENUM_LIMIT(framebufferDepthSampleCounts, SampleCountFlags)
  XE_UI_VULKAN_ENUM_LIMIT(framebufferStencilSampleCounts, SampleCountFlags)
  XE_UI_VULKAN_ENUM_LIMIT(framebufferNoAttachmentsSampleCounts, SampleCountFlags)
  XE_UI_VULKAN_ENUM_LIMIT(sampledImageColorSampleCounts, SampleCountFlags)
  XE_UI_VULKAN_ENUM_LIMIT(sampledImageIntegerSampleCounts, SampleCountFlags)
  XE_UI_VULKAN_ENUM_LIMIT(sampledImageDepthSampleCounts, SampleCountFlags)
  XE_UI_VULKAN_ENUM_LIMIT(sampledImageStencilSampleCounts, SampleCountFlags)
  XE_UI_VULKAN_LIMIT(standardSampleLocations)
  XE_UI_VULKAN_LIMIT(optimalBufferCopyOffsetAlignment)
  XE_UI_VULKAN_LIMIT(optimalBufferCopyRowPitchAlignment)
  XE_UI_VULKAN_LIMIT(nonCoherentAtomSize)

  if (with_gpu_emulation) {
    XE_UI_VULKAN_FEATURE(robustBufferAccess)
    XE_UI_VULKAN_FEATURE(fullDrawIndexUint32)
    XE_UI_VULKAN_FEATURE(independentBlend)
    XE_UI_VULKAN_FEATURE(geometryShader)
    XE_UI_VULKAN_FEATURE(tessellationShader)
    XE_UI_VULKAN_FEATURE(sampleRateShading)
    XE_UI_VULKAN_FEATURE(depthClamp)
    XE_UI_VULKAN_FEATURE(fillModeNonSolid)
    XE_UI_VULKAN_FEATURE(samplerAnisotropy)
    XE_UI_VULKAN_FEATURE(occlusionQueryPrecise)
    XE_UI_VULKAN_FEATURE(vertexPipelineStoresAndAtomics)
    XE_UI_VULKAN_FEATURE(fragmentStoresAndAtomics)
    XE_UI_VULKAN_FEATURE(shaderClipDistance)
    XE_UI_VULKAN_FEATURE(shaderCullDistance)
    XE_UI_VULKAN_FEATURE(sparseBinding)
    XE_UI_VULKAN_FEATURE(sparseResidencyBuffer)
    XE_UI_VULKAN_FEATURE(shaderInt16)
    // Runtime FSR uses formatless float storage images; XeSS also requests
    // formatless writes through its device requirements.
    XE_UI_VULKAN_FEATURE(shaderStorageImageReadWithoutFormat)
    XE_UI_VULKAN_FEATURE(shaderStorageImageWriteWithoutFormat)
  }
  // Presenter (NVIDIA Image Scaling writes the guest output format).
  XE_UI_VULKAN_FEATURE(shaderStorageImageExtendedFormats)
  if (with_swapchain && VulkanFrameGeneration::Requested()) {
    // The proxy's imported Vulkan calls bypass the backend proc-address bridge.
    // Its fullscreen pipelines use a non-unit static line width.
    XE_UI_VULKAN_FEATURE(wideLines)
  }
  if (ext_KHR_internally_synchronized_queues) {
    XE_UI_VULKAN_FEATURE_2(features_KHR_internally_synchronized_queues, internallySynchronizedQueues)
  }

  if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 2, 0)) {
    // AMD's replacement swapchain uses timeline semaphores even with FG disabled
    // for the current frame (menus and the first present included).
    if (with_swapchain && VulkanFrameGeneration::Requested()) {
      XE_UI_VULKAN_FEATURE_2(features_1_2, timelineSemaphore);
    }
    if (with_gpu_emulation) {
      XE_UI_VULKAN_FEATURE_2(features_1_2, samplerMirrorClampToEdge);
      XE_UI_VULKAN_FEATURE_2(features_1_2, uniformBufferStandardLayout);
      XE_UI_VULKAN_FEATURE_2(features_1_2, scalarBlockLayout);
      XE_UI_VULKAN_FEATURE_2(features_1_2, hostQueryReset);
      XE_UI_VULKAN_FEATURE_2(features_1_2, shaderFloat16);
      if (properties.vendorID == 0x8086 &&
          properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
        XE_UI_VULKAN_FEATURE_2(features_1_2, storageBuffer8BitAccess);
        XE_UI_VULKAN_FEATURE_2(features_1_2, uniformAndStorageBuffer8BitAccess);
      }
    }
  } else {
    if (ext_1_2_KHR_sampler_mirror_clamp_to_edge) {
      XE_UI_VULKAN_FEATURE_IMPLIED(samplerMirrorClampToEdge)
    }
    if (ext_1_2_EXT_host_query_reset && with_gpu_emulation) {
      XE_UI_VULKAN_FEATURE_2(features_EXT_host_query_reset, hostQueryReset);
    }
  }
  device->extensions_.ext_1_2_EXT_host_query_reset = ext_1_2_EXT_host_query_reset;

  if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 3, 0)) {
    if (with_gpu_emulation) {
      XE_UI_VULKAN_FEATURE_2(features_1_3, shaderDemoteToHelperInvocation);
      XE_UI_VULKAN_FEATURE_2(features_1_3, dynamicRendering);
    }
  } else {
    if (ext_1_3_KHR_dynamic_rendering) {
      if (with_gpu_emulation) {
        XE_UI_VULKAN_FEATURE_2(features_1_3_KHR_dynamic_rendering, dynamicRendering);
      }
    }
    if (ext_1_3_EXT_shader_demote_to_helper_invocation) {
      if (with_gpu_emulation) {
        XE_UI_VULKAN_FEATURE_2(features_1_3_EXT_shader_demote_to_helper_invocation,
                               shaderDemoteToHelperInvocation);
      }
    }
  }

  if (ext_KHR_portability_subset) {
    if (with_gpu_emulation) {
      XE_UI_VULKAN_FEATURE_2(features_KHR_portability_subset, constantAlphaColorBlendFactors)
      XE_UI_VULKAN_FEATURE_2(features_KHR_portability_subset, imageViewFormatReinterpretation)
      XE_UI_VULKAN_FEATURE_2(features_KHR_portability_subset, imageViewFormatSwizzle)
      XE_UI_VULKAN_FEATURE_2(features_KHR_portability_subset, pointPolygons)
      XE_UI_VULKAN_FEATURE_2(features_KHR_portability_subset, separateStencilMaskRef)
      XE_UI_VULKAN_FEATURE_2(features_KHR_portability_subset,
                             shaderSampleRateInterpolationFunctions)
    }
  } else {
    // Not a portability subset device.
    XE_UI_VULKAN_FEATURE_IMPLIED(constantAlphaColorBlendFactors)
    XE_UI_VULKAN_FEATURE_IMPLIED(imageViewFormatReinterpretation)
    XE_UI_VULKAN_FEATURE_IMPLIED(imageViewFormatSwizzle)
    XE_UI_VULKAN_FEATURE_IMPLIED(pointPolygons)
    XE_UI_VULKAN_FEATURE_IMPLIED(separateStencilMaskRef)
    XE_UI_VULKAN_FEATURE_IMPLIED(shaderSampleRateInterpolationFunctions)
  }

  if (ext_1_2_KHR_shader_float_controls) {
    XE_UI_VULKAN_PROPERTY_2(properties_1_2_KHR_shader_float_controls,
                            shaderSignedZeroInfNanPreserveFloat32);
    XE_UI_VULKAN_PROPERTY_2(properties_1_2_KHR_shader_float_controls,
                            shaderDenormFlushToZeroFloat32);
    XE_UI_VULKAN_PROPERTY_2(properties_1_2_KHR_shader_float_controls, shaderRoundingModeRTEFloat32);
    XE_UI_VULKAN_PROPERTY_2(properties_1_2_KHR_shader_float_controls, shaderRoundingModeRTZFloat32);
  }

  // Core in Vulkan 1.1, nothing to enable; zero (unsupported) without
  // VK_KHR_get_physical_device_properties2 or below 1.1.
  {
    constexpr VkShaderStageFlags kSubgroupVoteStages =
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT |
        VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
    device->properties_.subgroupVote =
        (properties_1_1_subgroup.supportedOperations & VK_SUBGROUP_FEATURE_VOTE_BIT) &&
        (properties_1_1_subgroup.supportedStages & kSubgroupVoteStages) == kSubgroupVoteStages;
  }

  if (ext_EXT_fragment_shader_interlock) {
    if (with_gpu_emulation) {
      XE_UI_VULKAN_FEATURE_2(features_EXT_fragment_shader_interlock, fragmentShaderSampleInterlock)
      XE_UI_VULKAN_FEATURE_2(features_EXT_fragment_shader_interlock, fragmentShaderPixelInterlock)
    }
  }

  if (device->extensions_.ext_EXT_sample_locations) {
    XE_UI_VULKAN_PROPERTY_2(properties_EXT_sample_locations, sampleLocationSampleCounts);
    XE_UI_VULKAN_PROPERTY_2(properties_EXT_sample_locations, variableSampleLocations);
  }

  if (ext_EXT_non_seamless_cube_map) {
    if (with_gpu_emulation) {
      XE_UI_VULKAN_FEATURE_2(features_EXT_non_seamless_cube_map, nonSeamlessCubeMap)
    }
  }

  // MoltenVK advertises fragment shader barycentrics, but SPIRV-Cross can't
  // translate the PerVertexKHR usage of precise interpolation to MSL, so leave
  // the shaders on hardware interpolation there.
  if ((ext_KHR_fragment_shader_barycentric || ext_NV_fragment_shader_barycentric) &&
      device->properties_.driverID != VK_DRIVER_ID_MOLTENVK) {
    if (with_gpu_emulation) {
      XE_UI_VULKAN_FEATURE_2(features_KHR_fragment_shader_barycentric, fragmentShaderBarycentric)
    }
  }

  if (device->extensions_.ext_EXT_custom_border_color) {
    if (with_gpu_emulation) {
      XE_UI_VULKAN_FEATURE_2(features_EXT_custom_border_color, customBorderColors)
      XE_UI_VULKAN_FEATURE_2(features_EXT_custom_border_color, customBorderColorWithoutFormat)
    }
    XE_UI_VULKAN_PROPERTY_2(properties_EXT_custom_border_color, maxCustomBorderColorSamplers)
  }

  if (device->extensions_.ext_KHR_push_descriptor) {
    XE_UI_VULKAN_PROPERTY_2(properties_KHR_push_descriptor, maxPushDescriptors)
  }

  if (device->extensions_.ext_EXT_robustness2) {
    if (with_gpu_emulation) {
      XE_UI_VULKAN_FEATURE_2(features_EXT_robustness2, nullDescriptor)
    }
  }

  if (device->extensions_.ext_EXT_conditional_rendering) {
    if (with_gpu_emulation) {
      XE_UI_VULKAN_FEATURE_2(features_EXT_conditional_rendering, conditionalRendering)
    }
  }

  if (device->extensions_.ext_EXT_depth_bias_control) {
    if (with_gpu_emulation) {
      XE_UI_VULKAN_FEATURE_2(features_EXT_depth_bias_control, depthBiasControl)
      XE_UI_VULKAN_FEATURE_2(features_EXT_depth_bias_control,
                             leastRepresentableValueForceUnormRepresentation)
      XE_UI_VULKAN_FEATURE_2(features_EXT_depth_bias_control, depthBiasExact)
    }
  }

  if (ext_EXT_present_mode_fifo_latest_ready || ext_KHR_present_mode_fifo_latest_ready) {
    XE_UI_VULKAN_FEATURE_2(features_KHR_present_mode_fifo_latest_ready, presentModeFifoLatestReady)
  }
  if (ext_KHR_compute_shader_derivatives || ext_NV_compute_shader_derivatives) {
    XE_UI_VULKAN_FEATURE_2(features_compute_shader_derivatives, computeDerivativeGroupQuads)
    XE_UI_VULKAN_FEATURE_2(features_compute_shader_derivatives, computeDerivativeGroupLinear)
  }

#undef XE_UI_VULKAN_LIMIT
#undef XE_UI_VULKAN_ENUM_LIMIT
#undef XE_UI_VULKAN_FEATURE
#undef XE_UI_VULKAN_PROPERTY_2
#undef XE_UI_VULKAN_ENUM_PROPERTY_2
#undef XE_UI_VULKAN_FEATURE_2

  // Intel XeSS (ui/vulkan/xess.h), when libxess.dll is there and the instance
  // has XeSS's requirements: its device extensions and features, so the native
  // temporal upscaler can switch to XeSS while the game runs. A device that
  // fails to be created with them is created again without (no XeSS).
  FeatureChainAddition xess_features;
  const size_t enabled_extension_count_without_xess = enabled_extensions.size();
  bool xess_added = false;
  if (with_gpu_emulation && vulkan_instance->xess_ready()) {
    std::vector<const char*> xess_extensions;
    const void* xess_chain = nullptr;
    std::string reason;
    if (XessDeviceRequirements(vulkan_instance->instance(), physical_device, xess_extensions,
                               xess_chain, reason) &&
        xess_features.Add(xess_chain, enabled_features, device_create_info, reason)) {
      for (const char* name : xess_extensions) {
        if (std::none_of(enabled_extensions.begin(), enabled_extensions.end(),
                         [name](const char* enabled) { return !std::strcmp(enabled, name); })) {
          enabled_extensions.push_back(name);
        }
      }
      device_create_info.enabledExtensionCount = uint32_t(enabled_extensions.size());
      device_create_info.ppEnabledExtensionNames = enabled_extensions.data();
      xess_added = true;
      REXLOG_INFO("Intel XeSS: device requirements enabled (extensions: {})",
                  xess_extensions.empty() ? std::string("none")
                                          : fmt::format("{}", fmt::join(xess_extensions, ", ")));
    } else {
      xess_features.Undo(device_create_info);
      device->xess_note_ = reason;
      REXLOG_INFO("Intel XeSS unavailable on '{}': {}", properties.deviceName, reason);
    }
  } else if (with_gpu_emulation) {
    device->xess_note_ = vulkan_instance->xess_note();
  }

  // NVIDIA NGX (ui/vulkan/ngx.h): DLSS on GPU emulation devices, DLSS Frame
  // Generation on presentation devices, when their DLLs are there and NGX
  // supports this GPU and driver: their device extensions and features. A
  // device that fails to be created with them is created again without.
  FeatureChainAddition ngx_sr_features, ngx_fg_features;
  const size_t enabled_extension_count_without_ngx = enabled_extensions.size();
  bool ngx_added = false;
  for (const ngx::Feature feature : {ngx::Feature::kSuperResolution, ngx::Feature::kFrameGeneration}) {
    const bool sr = feature == ngx::Feature::kSuperResolution;
    std::string& note = sr ? device->ngx_sr_note_ : device->ngx_fg_note_;
    if (!(sr ? with_gpu_emulation : with_swapchain)) {
      note = sr ? "not a GPU emulation device" : "not a presentation device";
      continue;
    }
    if (!vulkan_instance->ngx_ready()) {
      note = vulkan_instance->ngx_note().empty() ? std::string("NGX unavailable") : vulkan_instance->ngx_note();
      continue;
    }
    std::vector<const char*> ngx_extensions;
    ngx::DeviceFeatures ngx_device_features;
    FeatureChainAddition& addition = sr ? ngx_sr_features : ngx_fg_features;
    if (ngx::DeviceRequirements(*vulkan_instance, physical_device, feature, ngx_extensions, ngx_device_features,
                                note) &&
        addition.Add(ngx_device_features.chain(), enabled_features, device_create_info, note)) {
      for (const char* name : ngx_extensions) {
        if (std::none_of(enabled_extensions.begin(), enabled_extensions.end(),
                         [name](const char* enabled) { return !std::strcmp(enabled, name); })) {
          enabled_extensions.push_back(name);
        }
      }
      (sr ? device->ngx_sr_ready_ : device->ngx_fg_ready_) = true;
      ngx_added = true;
      REXLOG_INFO("NVIDIA {}: device requirements enabled (extensions: {})", ngx::FeatureName(feature),
                  ngx_extensions.empty() ? std::string("none") : fmt::format("{}", fmt::join(ngx_extensions, ", ")));
    } else {
      addition.Undo(device_create_info);
      REXLOG_INFO("NVIDIA {} unavailable on '{}': {}", ngx::FeatureName(feature), properties.deviceName, note);
    }
  }
  device_create_info.enabledExtensionCount = uint32_t(enabled_extensions.size());
  device_create_info.ppEnabledExtensionNames = enabled_extensions.data();

  // Create the device.

  VkResult device_create_result =
      ifn.vkCreateDevice(physical_device, &device_create_info, nullptr, &device->device_);
  if (device_create_result != VK_SUCCESS && ngx_added) {
    REXLOG_WARN("Vulkan device '{}' failed with NVIDIA NGX's requirements ({}); creating it without DLSS",
                properties.deviceName, vk::to_string(vk::Result(device_create_result)));
    ngx_fg_features.Undo(device_create_info);
    ngx_sr_features.Undo(device_create_info);
    enabled_extensions.resize(enabled_extension_count_without_ngx);
    device_create_info.enabledExtensionCount = uint32_t(enabled_extensions.size());
    device_create_info.ppEnabledExtensionNames = enabled_extensions.data();
    for (const bool sr : {true, false}) {
      if (!(sr ? device->ngx_sr_ready_ : device->ngx_fg_ready_)) continue;
      (sr ? device->ngx_sr_ready_ : device->ngx_fg_ready_) = false;
      (sr ? device->ngx_sr_note_ : device->ngx_fg_note_) = "the device failed to be created with NGX's requirements";
    }
    ngx_added = false;
    device_create_result =
        ifn.vkCreateDevice(physical_device, &device_create_info, nullptr, &device->device_);
  }
  if (device_create_result != VK_SUCCESS && xess_added) {
    REXLOG_WARN("Vulkan device '{}' failed with Intel XeSS's requirements ({}); creating it without XeSS",
                properties.deviceName, vk::to_string(vk::Result(device_create_result)));
    xess_features.Undo(device_create_info);
    enabled_extensions.resize(enabled_extension_count_without_xess);
    device_create_info.enabledExtensionCount = uint32_t(enabled_extensions.size());
    device_create_info.ppEnabledExtensionNames = enabled_extensions.data();
    xess_added = false;
    device->xess_note_ = "the device failed to be created with XeSS's requirements";
    device_create_result =
        ifn.vkCreateDevice(physical_device, &device_create_info, nullptr, &device->device_);
  }
  device->xess_ready_ = xess_added;
  if (device_create_result != VK_SUCCESS) {
    REXLOG_ERROR(
        "Failed to create a Vulkan logical device from the physical device "
        "'{}': {}",
        properties.deviceName, vk::to_string(vk::Result(device_create_result)));
    return nullptr;
  }

  // Load device functions.

  bool functions_loaded = true;

  Functions& dfn = device->functions_;

#define XE_UI_VULKAN_FUNCTION(name) \
  functions_loaded &=               \
      (dfn.name = PFN_##name(ifn.vkGetDeviceProcAddr(device->device_, #name))) != nullptr;

  // Vulkan 1.0.
#include <rex/ui/vulkan/functions/device_1_0.inc>

  // Extensions promoted to a Vulkan version supported by the device.
#define XE_UI_VULKAN_FUNCTION_PROMOTED(extension_name, core_name)                                \
  functions_loaded &=                                                                            \
      (dfn.core_name = PFN_##core_name(ifn.vkGetDeviceProcAddr(device->device_, #core_name))) != \
      nullptr;
  if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0)) {
#include <rex/ui/vulkan/functions/device_1_1_khr_bind_memory2.inc>
#include <rex/ui/vulkan/functions/device_1_1_khr_get_memory_requirements2.inc>
  }
  if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 2, 0)) {
#include <rex/ui/vulkan/functions/device_1_2_ext_host_query_reset.inc>
  }
  if (properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 3, 0)) {
#include <rex/ui/vulkan/functions/device_1_3_khr_dynamic_rendering.inc>
#include <rex/ui/vulkan/functions/device_1_3_khr_maintenance4.inc>
  }
#undef XE_UI_VULKAN_FUNCTION_PROMOTED

  // Non-promoted extensions, and extensions promoted to a Vulkan version not
  // supported by the device.
#define XE_UI_VULKAN_FUNCTION_PROMOTED(extension_name, core_name) \
  functions_loaded &= (dfn.core_name = PFN_##core_name(           \
                           ifn.vkGetDeviceProcAddr(device->device_, #extension_name))) != nullptr;
  if (properties.apiVersion < VK_MAKE_API_VERSION(0, 1, 1, 0)) {
    if (device->extensions_.ext_1_1_KHR_get_memory_requirements2) {
#include <rex/ui/vulkan/functions/device_1_1_khr_get_memory_requirements2.inc>
    }
    if (device->extensions_.ext_1_1_KHR_bind_memory2) {
#include <rex/ui/vulkan/functions/device_1_1_khr_bind_memory2.inc>
    }
  }
  if (properties.apiVersion < VK_MAKE_API_VERSION(0, 1, 2, 0)) {
    if (device->extensions_.ext_1_2_EXT_host_query_reset) {
#include <rex/ui/vulkan/functions/device_1_2_ext_host_query_reset.inc>
    }
  }
  if (properties.apiVersion < VK_MAKE_API_VERSION(0, 1, 3, 0)) {
    if (device->extensions_.ext_1_3_KHR_dynamic_rendering) {
#include <rex/ui/vulkan/functions/device_1_3_khr_dynamic_rendering.inc>
    }
    if (device->extensions_.ext_1_3_KHR_maintenance4) {
#include <rex/ui/vulkan/functions/device_1_3_khr_maintenance4.inc>
    }
  }
  if (device->extensions_.ext_KHR_swapchain) {
#include <rex/ui/vulkan/functions/device_khr_swapchain.inc>
  }
  if (device->extensions_.ext_EXT_conditional_rendering) {
#include <rex/ui/vulkan/functions/device_ext_conditional_rendering.inc>
  }
  if (device->extensions_.ext_EXT_depth_bias_control) {
#include <rex/ui/vulkan/functions/device_ext_depth_bias_control.inc>
  }
  if (device->extensions_.ext_KHR_push_descriptor) {
#include <rex/ui/vulkan/functions/device_khr_push_descriptor.inc>
  }
#undef XE_UI_VULKAN_FUNCTION_PROMOTED

#undef XE_UI_VULKAN_FUNCTION

  if (!functions_loaded) {
    REXLOG_ERROR("Failed to get all Vulkan device function pointers for '{}'",
                 properties.deviceName);
    return nullptr;
  }

  // Get the queues.
  if (device->extensions_.ext_AMD_buffer_marker) {
    dfn.vkCmdWriteBufferMarkerAMD = reinterpret_cast<PFN_vkCmdWriteBufferMarkerAMD>(
        ifn.vkGetDeviceProcAddr(device->device_, "vkCmdWriteBufferMarkerAMD"));
  }
  if (device->extensions_.ext_NV_device_diagnostic_checkpoints) {
    dfn.vkCmdSetCheckpointNV = reinterpret_cast<PFN_vkCmdSetCheckpointNV>(
        ifn.vkGetDeviceProcAddr(device->device_, "vkCmdSetCheckpointNV"));
    dfn.vkGetQueueCheckpointDataNV = reinterpret_cast<PFN_vkGetQueueCheckpointDataNV>(
        ifn.vkGetDeviceProcAddr(device->device_, "vkGetQueueCheckpointDataNV"));
  }

  const auto get_device_queue2 =
      internally_synchronized_queues
          ? reinterpret_cast<PFN_vkGetDeviceQueue2>(
                ifn.vkGetDeviceProcAddr(device->device_, "vkGetDeviceQueue2"))
          : nullptr;
  if (internally_synchronized_queues && !get_device_queue2) {
    REXLOG_ERROR("Internally synchronized Vulkan queues require vkGetDeviceQueue2");
    return nullptr;
  }
  for (size_t queue_family_index = 0; queue_family_index < device->queue_families_.size();
       ++queue_family_index) {
    QueueFamily& queue_family = device->queue_families_[queue_family_index];
    for (size_t queue_index = 0; queue_index < queue_family.queues.size(); ++queue_index) {
      VkQueue queue;
      if (get_device_queue2) {
        VkDeviceQueueInfo2 queue_info{};
        queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2;
        queue_info.flags = VK_DEVICE_QUEUE_CREATE_INTERNALLY_SYNCHRONIZED_BIT_KHR;
        queue_info.queueFamilyIndex = uint32_t(queue_family_index);
        queue_info.queueIndex = uint32_t(queue_index);
        get_device_queue2(device->device_, &queue_info, &queue);
      } else {
        dfn.vkGetDeviceQueue(device->device_, uint32_t(queue_family_index), uint32_t(queue_index),
                             &queue);
      }
      queue_family.queues[queue_index] = std::make_unique<Queue>(queue);
    }
  }

  // Get the memory types.

  VkPhysicalDeviceMemoryProperties memory_properties;
  ifn.vkGetPhysicalDeviceMemoryProperties(physical_device, &memory_properties);
  for (uint32_t memory_type_index = 0; memory_type_index < memory_properties.memoryTypeCount;
       ++memory_type_index) {
    const uint32_t memory_type_bit = uint32_t(1) << memory_type_index;
    const VkMemoryPropertyFlags memory_type_flags =
        memory_properties.memoryTypes[memory_type_index].propertyFlags;
    if (memory_type_flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
      device->memory_types_.device_local |= memory_type_bit;
    }
    if (memory_type_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
      device->memory_types_.host_visible |= memory_type_bit;
    }
    if (memory_type_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) {
      device->memory_types_.host_coherent |= memory_type_bit;
    }
    if (memory_type_flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) {
      device->memory_types_.host_cached |= memory_type_bit;
    }
    constexpr VkMemoryPropertyFlags kDeviceLocalHostVisible =
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const uint32_t heap_index = memory_properties.memoryTypes[memory_type_index].heapIndex;
    if ((memory_type_flags & kDeviceLocalHostVisible) == kDeviceLocalHostVisible &&
        heap_index < memory_properties.memoryHeapCount &&
        memory_properties.memoryHeaps[heap_index].size > (VkDeviceSize(256) << 20)) {
      device->memory_types_.device_local_host_visible_large |= memory_type_bit;
    }
  }

  device->InitializeBreadcrumbs();
  return device;
}

VulkanDevice::~VulkanDevice() {
  if (device_) {
    // NGX's features and state of this device (ui/vulkan/ngx.h), if any.
    ngx::Shutdown(device_);
    DestroyBreadcrumbs();
    vulkan_instance_->functions().vkDestroyDevice(device_, nullptr);
  }
}

void VulkanDevice::DestroyBreadcrumbs() {
  if (breadcrumb_mapping_) functions_.vkUnmapMemory(device_, breadcrumb_memory_);
  if (breadcrumb_buffer_) functions_.vkDestroyBuffer(device_, breadcrumb_buffer_, nullptr);
  if (breadcrumb_memory_) functions_.vkFreeMemory(device_, breadcrumb_memory_, nullptr);
  breadcrumb_mapping_ = nullptr;
  breadcrumb_buffer_ = VK_NULL_HANDLE;
  breadcrumb_memory_ = VK_NULL_HANDLE;
}

void VulkanDevice::InitializeBreadcrumbs() {
  breadcrumb_nv_ = functions_.vkCmdSetCheckpointNV && functions_.vkGetQueueCheckpointDataNV;
  const char* force = std::getenv("REX_TEST_GPU_BREADCRUMBS");
  if (functions_.vkCmdWriteBufferMarkerAMD && !(force && std::strcmp(force, "nv") == 0)) {
    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    // [0]: the last breadcrumb finished; [1]: the last draw whose work before
    // it finished (EmitSetupBreadcrumb).
    buffer.size = 2 * sizeof(uint32_t);
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    buffer.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (functions_.vkCreateBuffer(device_, &buffer, nullptr, &breadcrumb_buffer_) == VK_SUCCESS) {
      VkMemoryRequirements requirements;
      functions_.vkGetBufferMemoryRequirements(device_, breadcrumb_buffer_, &requirements);
      const uint32_t types = requirements.memoryTypeBits & memory_types_.host_visible & memory_types_.host_coherent;
      for (uint32_t type = 0; type < 32; ++type) {
        if (!(types & (uint32_t(1) << type))) continue;
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = type;
        if (functions_.vkAllocateMemory(device_, &allocation, nullptr, &breadcrumb_memory_) == VK_SUCCESS &&
            functions_.vkBindBufferMemory(device_, breadcrumb_buffer_, breadcrumb_memory_, 0) == VK_SUCCESS &&
            functions_.vkMapMemory(device_, breadcrumb_memory_, 0, VK_WHOLE_SIZE, 0, &breadcrumb_mapping_) == VK_SUCCESS) {
          static_cast<uint32_t*>(breadcrumb_mapping_)[0] = 0;
          static_cast<uint32_t*>(breadcrumb_mapping_)[1] = 0;
          breadcrumb_nv_ = false;
          break;
        }
        DestroyBreadcrumbs();
        break;
      }
    }
    if (!breadcrumb_mapping_) DestroyBreadcrumbs();
  }
  REXLOG_INFO("Vulkan GPU breadcrumbs: {}", breadcrumb_mapping_ ? "AMD buffer marker" :
              breadcrumb_nv_ ? "NV diagnostic checkpoints" : "unavailable or disabled");
}

uint32_t VulkanDevice::RecordBreadcrumb(const ::rex::ui::GpuBreadcrumb& entry) const {
  return (breadcrumb_mapping_ || breadcrumb_nv_) && !IsLost() ? breadcrumb_trail_.Record(entry) : 0;
}

void VulkanDevice::EmitBreadcrumb(VkCommandBuffer command_buffer, uint32_t sequence) const {
  if (!sequence) return;
  if (breadcrumb_mapping_) {
    functions_.vkCmdWriteBufferMarkerAMD(command_buffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                        breadcrumb_buffer_, 0, sequence);
  } else if (breadcrumb_nv_) {
    functions_.vkCmdSetCheckpointNV(command_buffer, reinterpret_cast<void*>(uintptr_t(sequence)));
  }
}

bool VulkanDevice::CanMarkBreadcrumbSetup() const {
  return breadcrumb_mapping_ && REXCVAR_GET(gpu_device_lost_setup_breadcrumbs);
}

void VulkanDevice::EmitSetupBreadcrumb(VkCommandBuffer command_buffer, uint32_t sequence) const {
  if (sequence && breadcrumb_mapping_) {
    functions_.vkCmdWriteBufferMarkerAMD(command_buffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                        breadcrumb_buffer_, sizeof(uint32_t), sequence);
  }
}

void VulkanDevice::LogBreadcrumbs(bool query_lost_device) const {
  auto describe = [&](const char* label, uint32_t sequence) {
    auto entry = breadcrumb_trail_.Find(sequence);
    if (!entry) {
      REXLOG_ERROR("GPU breadcrumbs {} #{}: {}", label, sequence,
                   sequence ? "not recorded or no longer retained" : "none reached");
      return;
    }
    REXLOG_ERROR("GPU breadcrumbs {} #{}: {} submission {}, frame {}, VS {:016X}, PS {:016X}, {} vertices",
                 label, sequence, entry->resolve ? "resolve" : "draw", entry->submission,
                 entry->frame, entry->vertex_shader, entry->pixel_shader, entry->vertices);
  };
  if (breadcrumb_mapping_) {
    const uint32_t finished = static_cast<volatile uint32_t*>(breadcrumb_mapping_)[0];
    const uint32_t setup_finished = static_cast<volatile uint32_t*>(breadcrumb_mapping_)[1];
    describe("last finished", finished);
    describe("first unconfirmed", finished == UINT32_MAX ? 1 : finished + 1);
    const std::string details =
        ::rex::ui::DescribeGpuBreadcrumbDetails(breadcrumb_trail_, finished, setup_finished);
    if (!details.empty()) {
      REXLOG_ERROR("{}", details);
    }
  } else if (breadcrumb_nv_ && query_lost_device) {
    // This read-only query has no queue host-synchronization requirement.
    // Do not take queue mutexes from the loss path (another thread may be in submit).
    const auto queue = queue_families_[queue_family_graphics_compute_].queues[0]->queue;
    uint32_t count = 0;
    functions_.vkGetQueueCheckpointDataNV(queue, &count, nullptr);
    std::vector<VkCheckpointDataNV> data(count);
    for (auto& item : data) item.sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV;
    functions_.vkGetQueueCheckpointDataNV(queue, &count, data.data());
    for (uint32_t i = 0; i < count; ++i) {
      const auto sequence = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(data[i].pCheckpointMarker));
      REXLOG_ERROR("GPU NV checkpoint stage 0x{:X}", uint32_t(data[i].stage));
      describe("reached", sequence);
      if (data[i].stage == VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT) {
        describe("first unconfirmed", sequence == UINT32_MAX ? 1 : sequence + 1);
        const std::string details =
            ::rex::ui::DescribeGpuBreadcrumbDetails(breadcrumb_trail_, sequence, 0);
        if (!details.empty()) {
          REXLOG_ERROR("{}", details);
        }
      }
    }
  }
}

std::vector<std::unique_lock<std::recursive_mutex>> VulkanDevice::AcquireAllQueues() const {
  std::vector<std::recursive_mutex*> mutexes;
  for (const QueueFamily& family : queue_families_)
    for (const std::unique_ptr<Queue>& queue : family.queues) mutexes.push_back(&queue->mutex);
  std::vector<std::unique_lock<std::recursive_mutex>> locks;
  if (mutexes.empty()) return locks;
  // std::lock's scheme for a run-time count: wait for one, try the rest; on a
  // busy one let all go and wait for that one first.
  size_t first = 0;
  for (;;) {
    locks.clear();
    locks.emplace_back(*mutexes[first]);
    size_t busy = mutexes.size();
    for (size_t i = 1; i < mutexes.size(); ++i) {
      const size_t index = (first + i) % mutexes.size();
      std::unique_lock<std::recursive_mutex> lock(*mutexes[index], std::try_to_lock);
      if (!lock.owns_lock()) {
        busy = index;
        break;
      }
      locks.push_back(std::move(lock));
    }
    if (busy == mutexes.size()) return locks;
    first = busy;
    std::this_thread::yield();
  }
}

VulkanDevice::Queue* VulkanDevice::FindQueue(VkQueue queue) const {
  for (const QueueFamily& family : queue_families_)
    for (const std::unique_ptr<Queue>& candidate : family.queues)
      if (candidate->queue == queue) return candidate.get();
  return nullptr;
}

bool VulkanDevice::SetLost() noexcept {
  if (lost_.exchange(true, std::memory_order_acq_rel)) return false;
  try {
    LogBreadcrumbs();
    rex::FlushLogging();
  } catch (...) {}
  return true;
}

VulkanDevice::VulkanDevice(const VulkanInstance* const vulkan_instance,
                           const VkPhysicalDevice physical_device)
    : vulkan_instance_(vulkan_instance), physical_device_(physical_device) {
  assert_not_null(vulkan_instance);
  assert_not_null(physical_device);
}

}  // namespace vulkan
}  // namespace ui
}  // namespace rex
