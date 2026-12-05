#pragma once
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

#include <memory>
#include <string>
#include <vector>

#include <rex/platform.h>
#include <rex/platform/dynlib.h>
#include <rex/ui/renderdoc_api.h>
#include <rex/ui/vulkan/api.h>

namespace rex {
namespace ui {
namespace vulkan {

class VulkanInstance {
 public:
  static std::unique_ptr<VulkanInstance> Create(bool with_surface, bool try_enable_validation);

  VulkanInstance(const VulkanInstance&) = delete;
  VulkanInstance& operator=(const VulkanInstance&) = delete;
  VulkanInstance(VulkanInstance&&) = delete;
  VulkanInstance& operator=(VulkanInstance&&) = delete;

  ~VulkanInstance();

  // nullptr if RenderDoc is not connected.
  RenderDocAPI* renderdoc_api() const { return renderdoc_api_.get(); }

  struct Functions {
    // From the loader module.
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
    PFN_vkDestroyInstance vkDestroyInstance = nullptr;

    // From vkGetInstanceProcAddr for nullptr.
    PFN_vkCreateInstance vkCreateInstance = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties vkEnumerateInstanceExtensionProperties = nullptr;
    PFN_vkEnumerateInstanceLayerProperties vkEnumerateInstanceLayerProperties = nullptr;
    // Vulkan 1.1.
    PFN_vkEnumerateInstanceVersion vkEnumerateInstanceVersion = nullptr;

    // From vkGetInstanceProcAddr for the instance.
#define XE_UI_VULKAN_FUNCTION(name) PFN_##name name = nullptr;
#define XE_UI_VULKAN_FUNCTION_PROMOTED(extension_name, core_name) \
  PFN_##core_name core_name = nullptr;
#include <rex/ui/vulkan/functions/instance_1_0.inc>
    // VK_KHR_surface (#1)
#include <rex/ui/vulkan/functions/instance_khr_surface.inc>
    // VK_KHR_xcb_surface (#6)
#ifdef VK_USE_PLATFORM_XCB_KHR
#include <rex/ui/vulkan/functions/instance_khr_xcb_surface.inc>
#endif
    // VK_KHR_wayland_surface (#7)
#ifdef VK_USE_PLATFORM_WAYLAND_KHR
#include <rex/ui/vulkan/functions/instance_khr_wayland_surface.inc>
#endif
    // VK_KHR_android_surface (#9)
#ifdef VK_USE_PLATFORM_ANDROID_KHR
#include <rex/ui/vulkan/functions/instance_khr_android_surface.inc>
#endif
    // VK_KHR_win32_surface (#10)
#ifdef VK_USE_PLATFORM_WIN32_KHR
#include <rex/ui/vulkan/functions/instance_khr_win32_surface.inc>
#endif
    // VK_EXT_metal_surface (#217)
#ifdef VK_USE_PLATFORM_METAL_EXT
#include <rex/ui/vulkan/functions/instance_ext_metal_surface.inc>
#endif
    // VK_KHR_get_physical_device_properties2 (#60, promoted to 1.1)
#include <rex/ui/vulkan/functions/instance_1_1_khr_get_physical_device_properties2.inc>
    // VK_EXT_debug_utils (#129)
#include <rex/ui/vulkan/functions/instance_ext_debug_utils.inc>
#undef XE_UI_VULKAN_FUNCTION_PROMOTED
#undef XE_UI_VULKAN_FUNCTION
    // VK_EXT_debug_utils command buffer labels (the native renderer's gpu_debug_markers): loaded
    // when the extension is, but not required for the instance; null when the
    // implementation doesn't give them.
    PFN_vkCmdBeginDebugUtilsLabelEXT vkCmdBeginDebugUtilsLabelEXT = nullptr;
    PFN_vkCmdEndDebugUtilsLabelEXT vkCmdEndDebugUtilsLabelEXT = nullptr;
  };

  const Functions& functions() const { return functions_; }

  uint32_t api_version() const { return api_version_; }

  // Also set to true if the version of the Vulkan API they were promoted to it
  // supported (with the `ext_major_minor_` prefix rather than `ext_`).
  struct Extensions {
    bool ext_KHR_surface = false;  // #1
#ifdef VK_USE_PLATFORM_XCB_KHR
    bool ext_KHR_xcb_surface = false;  // #6
#endif
#ifdef VK_USE_PLATFORM_WAYLAND_KHR
    bool ext_KHR_wayland_surface = false;  // #7
#endif
#ifdef VK_USE_PLATFORM_ANDROID_KHR
    bool ext_KHR_android_surface = false;  // #9
#endif
#ifdef VK_USE_PLATFORM_WIN32_KHR
    bool ext_KHR_win32_surface = false;  // #10
#endif
#ifdef VK_USE_PLATFORM_METAL_EXT
    bool ext_EXT_metal_surface = false;  // #217
#endif
    bool ext_1_1_KHR_get_physical_device_properties2 = false;  // #60
    // Required by the device's VK_EXT_full_screen_exclusive.
    bool ext_KHR_get_surface_capabilities2 = false;  // #120
    bool ext_EXT_debug_utils = false;                          // #129
    // From the validation layer, with vulkan_validation_sync.
    bool ext_EXT_validation_features = false;      // #248
    bool ext_KHR_portability_enumeration = false;  // #395
  };

  const Extensions& extensions() const { return extensions_; }

  VkInstance instance() const { return instance_; }

  void EnumeratePhysicalDevices(std::vector<VkPhysicalDevice>& physical_devices_out) const;

  // Intel XeSS's instance extensions and API version are enabled
  // (ui/vulkan/xess.h; libxess.dll next to the executable); else why not.
  bool xess_ready() const { return xess_ready_; }
  const std::string& xess_note() const { return xess_note_; }
  // NVIDIA NGX's instance extensions are enabled (ui/vulkan/ngx.h: DLSS or
  // DLSS Frame Generation DLLs next to the executable); else why not.
  bool ngx_ready() const { return ngx_ready_; }
  const std::string& ngx_note() const { return ngx_note_; }

 private:
  explicit VulkanInstance() = default;

  std::unique_ptr<RenderDocAPI> renderdoc_api_;

  rex::platform::DynamicLibrary loader_;

  Functions functions_;

  uint32_t api_version_ = VK_MAKE_API_VERSION(0, 1, 0, 0);

  Extensions extensions_;

  VkInstance instance_ = nullptr;

  bool xess_ready_ = false;
  std::string xess_note_;
  bool ngx_ready_ = false;
  std::string ngx_note_;

  static VkBool32 DebugUtilsMessengerCallback(
      VkDebugUtilsMessageSeverityFlagBitsEXT message_severity,
      VkDebugUtilsMessageTypeFlagsEXT message_types,
      const VkDebugUtilsMessengerCallbackDataEXT* callback_data, void* user_data);

  VkDebugUtilsMessengerEXT debug_utils_messenger_ = VK_NULL_HANDLE;
};

}  // namespace vulkan
}  // namespace ui
}  // namespace rex
