// FidelityFX's Vulkan shaders infer storage formats from HLSL types,
// although the provider may bind a lower-precision image. Use Vulkan's
// formatless storage access (as DXC's -fspv-use-unknown-image-format does).
// Caller must enable shaderStorageImageRead/WriteWithoutFormat first.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>
#ifndef SPV_ENABLE_UTILITY_CODE
#define SPV_ENABLE_UTILITY_CODE
#endif
#include <SPIRV/spirv.hpp>
#include <vulkan/vulkan.h>
#include <rex/logging.h>

namespace rex::ui::vulkan {
// Some FG kernels store float3 into an RGBA output. Formatless writes must
// supply all the bound image's components: preserve RGB and make alpha opaque.
// Empty means unchanged / unsupported; the provider's source stays immutable.
inline std::vector<uint32_t> ExpandFsrRgbImageWrites(std::span<const uint32_t> code) {
  if (code.size() < 5 || code[0] != spv::MagicNumber || !code[3])
    return {};
  uint32_t scalar = 0, rgb = 0, rgba = 0, one = 0;
  std::vector<uint32_t> image_types;
  std::unordered_map<uint32_t, uint32_t> value_types;
  for (size_t at = 5; at < code.size();) {
    const uint32_t size = code[at] >> 16, op = code[at] & 0xFFFF;
    if (!size || size > code.size() - at)
      return {};
    if (op == spv::OpTypeFloat && size == 3 && code[at + 2] == 32)
      scalar = code[at + 1];
    if (scalar && op == spv::OpTypeVector && size == 4 && code[at + 2] == scalar) {
      if (code[at + 3] == 3)
        rgb = code[at + 1];
      if (code[at + 3] == 4)
        rgba = code[at + 1];
    }
    if (scalar && op == spv::OpConstant && size == 4 && code[at + 1] == scalar &&
        code[at + 3] == 0x3F800000u)
      one = code[at + 2];
    if (scalar && op == spv::OpTypeImage && size >= 9 && code[at + 2] == scalar &&
        code[at + 3] == spv::Dim2D && !code[at + 6] && code[at + 7] == 2)
      image_types.push_back(code[at + 1]);
    bool has_result, has_type;
    spv::HasResultAndType(static_cast<spv::Op>(op), &has_result, &has_type);
    if (has_type && size >= 3)
      value_types.emplace(code[at + 2], code[at + 1]);
    at += size;
  }
  if (!rgb || image_types.empty())
    return {};
  auto expand = [&](size_t at) {
    if ((code[at] & 0xFFFF) != spv::OpImageWrite || (code[at] >> 16) < 4)
      return false;
    const auto texel = value_types.find(code[at + 3]);
    const auto image = value_types.find(code[at + 1]);
    return texel != value_types.end() && texel->second == rgb && image != value_types.end() &&
           std::find(image_types.begin(), image_types.end(), image->second) != image_types.end();
  };
  size_t writes = 0, functions = code.size();
  for (size_t at = 5; at < code.size(); at += code[at] >> 16) {
    writes += expand(at);
    if ((code[at] & 0xFFFF) == spv::OpFunction && functions == code.size())
      functions = at;
  }
  if (!writes || functions == code.size() ||
      uint64_t(code[3]) + writes + !rgba + !one > 0x003FFFFFu)
    return {};
  uint32_t next = code[3];
  std::vector<uint32_t> globals;
  if (!rgba) {
    rgba = next++;
    globals.insert(globals.end(), {0x00040017u, rgba, scalar, 4});
  }
  if (!one) {
    one = next++;
    globals.insert(globals.end(), {0x0004002Bu, scalar, one, 0x3F800000u});
  }
  std::vector<uint32_t> result(code.begin(), code.begin() + 5);
  for (size_t at = 5; at < code.size(); at += code[at] >> 16) {
    if (at == functions)
      result.insert(result.end(), globals.begin(), globals.end());
    const bool padded = expand(at);
    uint32_t texel = 0;
    if (padded) {
      texel = next++;
      result.insert(result.end(), {0x00050050u, rgba, texel, code[at + 3], one});
    }
    const size_t start = result.size();
    result.insert(result.end(), code.begin() + at, code.begin() + at + (code[at] >> 16));
    if (padded)
      result[start + 3] = texel;
  }
  result[3] = next;
  return result;
}

// Empty: unchanged or malformed. Never modifies the provider's source buffer.
// Images used by atomics, including reconstructed depth, stay typed.
inline std::vector<uint32_t> NormalizeFsrStorageImageFormats(std::span<const uint32_t> code) {
  if (code.size() < 5 || code[0] != spv::MagicNumber)
    return {};
  std::vector<uint32_t> floats, scalars, atomic_pointers, atomic_images;
  std::unordered_map<uint32_t, uint32_t> value_types, pointer_types;
  std::vector<size_t> images;
  bool read_cap = false, write_cap = false;
  size_t capabilities_end = 5;
  for (size_t at = 5; at < code.size();) {
    const uint32_t size = code[at] >> 16, op = code[at] & 0xFFFF;
    if (!size || size > code.size() - at)
      return {};
    // The FSR shaders use acyclic types. Recursive pointer types need a
    // different canonicalization order and are deliberately left untouched.
    if (op == spv::OpTypeForwardPointer)
      return {};
    if (op == spv::OpCapability && size == 2) {
      read_cap |= code[at + 1] == spv::CapabilityStorageImageReadWithoutFormat;
      write_cap |= code[at + 1] == spv::CapabilityStorageImageWriteWithoutFormat;
      if (at == capabilities_end)
        capabilities_end += size;
    }
    if (op == spv::OpTypeFloat && size == 3 && code[at + 2] == 32) {
      floats.push_back(code[at + 1]);
      scalars.push_back(code[at + 1]);
    }
    if (op == spv::OpTypeInt && size == 4 && code[at + 2] == 32)
      scalars.push_back(code[at + 1]);
    if (op == spv::OpTypePointer && size == 4)
      pointer_types.emplace(code[at + 1], code[at + 3]);
    bool has_result, has_type;
    spv::HasResultAndType(static_cast<spv::Op>(op), &has_result, &has_type);
    if (has_type && size >= 3)
      value_types.emplace(code[at + 2], code[at + 1]);
    at += size;
  }
  auto is_float = [&](uint32_t type) {
    return std::find(floats.begin(), floats.end(), type) != floats.end();
  };
  for (size_t at = 5; at < code.size(); at += code[at] >> 16) {
    const uint32_t size = code[at] >> 16, op = code[at] & 0xFFFF;
    if (op == spv::OpTypePointer && size == 4 && code[at + 2] == spv::StorageClassImage &&
        is_float(code[at + 3]))
      atomic_pointers.push_back(code[at + 1]);
    // Float image atomics require a concrete format. Do not rewrite a module
    // using them; FSR 3's reconstructed-depth atomics use uint instead.
    if (op == spv::OpImageTexelPointer && size >= 4 &&
        std::find(atomic_pointers.begin(), atomic_pointers.end(), code[at + 1]) !=
            atomic_pointers.end())
      return {};
    if (op == spv::OpImageTexelPointer && size >= 4) {
      const auto image = value_types.find(code[at + 3]);
      if (image == value_types.end())
        return {};
      const auto pointer = pointer_types.find(image->second);
      atomic_images.push_back(pointer == pointer_types.end() ? image->second : pointer->second);
    }
  }
  for (size_t at = 5; at < code.size(); at += code[at] >> 16) {
    const uint32_t size = code[at] >> 16, op = code[at] & 0xFFFF;
    if (op == spv::OpTypeImage && size >= 9 &&
        std::find(scalars.begin(), scalars.end(), code[at + 2]) != scalars.end() &&
        std::find(atomic_images.begin(), atomic_images.end(), code[at + 1]) ==
            atomic_images.end() &&
        code[at + 3] == spv::Dim2D && !code[at + 6] && code[at + 7] == 2 &&
        code[at + 8] != spv::ImageFormatUnknown)
      images.push_back(at + 8);
  }
  if (images.empty())
    return {};
  std::vector<uint32_t> result(code.begin(), code.end());
  for (size_t offset : images)
    result[offset] = spv::ImageFormatUnknown;

  // Different typed images can now describe the same Unknown image type.
  // SPIR-V forbids duplicate non-aggregate types: coalesce images and their
  // dependent pointer / sampled-image / function types before creating the
  // module. Rewrite type operands only, never numeric literals or value IDs.
  std::vector<std::pair<uint32_t, uint32_t>> aliases;
  std::vector<size_t> types;
  auto canonical = [&](uint32_t id) {
    for (const auto& alias : aliases)
      if (alias.first == id)
        return alias.second;
    return id;
  };
  auto coalescible = [](uint32_t op) {
    return op == spv::OpTypeImage || op == spv::OpTypePointer || op == spv::OpTypeSampledImage ||
           op == spv::OpTypeFunction;
  };
  for (size_t at = 5; at < result.size(); at += result[at] >> 16) {
    const uint32_t size = result[at] >> 16, op = result[at] & 0xFFFF;
    if (op == spv::OpTypePointer && size == 4) {
      result[at + 3] = canonical(result[at + 3]);
    } else if ((op == spv::OpTypeSampledImage || op == spv::OpTypeArray ||
                op == spv::OpTypeRuntimeArray) &&
               size >= 3) {
      result[at + 2] = canonical(result[at + 2]);
    } else if (op == spv::OpTypeFunction || op == spv::OpTypeStruct) {
      for (size_t operand = 2; operand < size; ++operand)
        result[at + operand] = canonical(result[at + operand]);
    }
    if (!coalescible(op) || size < 3)
      continue;
    auto same = std::find_if(types.begin(), types.end(), [&](size_t previous) {
      return result[previous] == result[at] &&
             std::equal(result.begin() + at + 2, result.begin() + at + size,
                        result.begin() + previous + 2);
    });
    if (same == types.end())
      types.push_back(at);
    else
      aliases.emplace_back(result[at + 1], result[*same + 1]);
  }
  std::vector<uint32_t> unique(result.begin(), result.begin() + 5);
  auto merged = [&](uint32_t id) {
    return std::any_of(aliases.begin(), aliases.end(),
                       [&](const auto& alias) { return alias.first == id || alias.second == id; });
  };
  for (size_t at = 5; at < result.size(); at += result[at] >> 16) {
    const uint32_t size = result[at] >> 16, op = result[at] & 0xFFFF;
    if (coalescible(op) && size >= 3 && canonical(result[at + 1]) != result[at + 1])
      continue;
    // Do not merge types with potentially different decorations. The FSR
    // compiler decorates image variables, rather than these type declarations.
    if ((op == spv::OpDecorate || op == spv::OpDecorateId) && size >= 3 && merged(result[at + 1]))
      return {};
    if (op == spv::OpGroupDecorate)
      for (size_t operand = 2; operand < size; ++operand)
        if (merged(result[at + operand]))
          return {};
    if (op == spv::OpName && size >= 3)
      result[at + 1] = canonical(result[at + 1]);
    bool has_result, has_type;
    spv::HasResultAndType(static_cast<spv::Op>(op), &has_result, &has_type);
    if (has_type && size >= 3)
      result[at + 1] = canonical(result[at + 1]);
    if (op == spv::OpFunction && size == 5)
      result[at + 4] = canonical(result[at + 4]);
    // Debug extended instructions may reference types in their argument list;
    // their grammar is external, so leave such modules alone.
    if (op == spv::OpExtInst)
      for (size_t operand = 5; operand < size; ++operand)
        if (canonical(result[at + operand]) != result[at + operand])
          return {};
    unique.insert(unique.end(), result.begin() + at, result.begin() + at + size);
  }
  std::vector<uint32_t> capabilities;
  if (!read_cap)
    capabilities.insert(capabilities.end(),
                        {0x00020011u, spv::CapabilityStorageImageReadWithoutFormat});
  if (!write_cap)
    capabilities.insert(capabilities.end(),
                        {0x00020011u, spv::CapabilityStorageImageWriteWithoutFormat});
  unique.insert(unique.begin() + capabilities_end, capabilities.begin(), capabilities.end());
  return unique;
}

// The global formatless features don't cover every format: a storage image
// read or written as Unknown needs its view format to support that too
// (VUID-vkCmdDispatch-OpTypeImage-07027/07028). The view formats an image may
// be bound in as storage: its own, and with a format list, those (a mutable
// image without a list may take any compatible format: only its own checked).
inline std::vector<VkFormat> FsrStorageViewFormats(const VkImageCreateInfo& info) {
  std::vector<VkFormat> formats;
  if (!(info.usage & VK_IMAGE_USAGE_STORAGE_BIT))
    return formats;
  formats.push_back(info.format);
  if (!(info.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
    return formats;
  for (auto* next = static_cast<const VkBaseInStructure*>(info.pNext); next; next = next->pNext) {
    if (next->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)
      continue;
    const auto& list = *reinterpret_cast<const VkImageFormatListCreateInfo*>(next);
    for (uint32_t i = 0; i < list.viewFormatCount; ++i)
      if (std::find(formats.begin(), formats.end(), list.pViewFormats[i]) == formats.end())
        formats.push_back(list.pViewFormats[i]);
  }
  return formats;
}

// Per-format formatless storage support on the FSR device, each format queried
// once; a missing one is logged (FidelityFX's adapted shaders access it so).
class FsrStorageFormats {
 public:
  // Vulkan 1.3 (VkFormatProperties3); without it nothing is checked.
  static void SetDevice(VkPhysicalDevice physical_device, PFN_vkGetPhysicalDeviceFormatProperties2 get) {
    State& s = state();
    std::lock_guard lock(s.mutex);
    if (s.physical_device != physical_device || s.get != get)
      s.checked.clear();  // SR and FG share a device: each format logged once.
    s.physical_device = physical_device;
    s.get = get;
  }
  // False: the format lacks formatless storage reads or writes.
  static bool Check(VkFormat format) {
    State& s = state();
    std::lock_guard lock(s.mutex);
    if (!s.get || format == VK_FORMAT_UNDEFINED)
      return true;
    for (const auto& [checked, supported] : s.checked)
      if (checked == format)
        return supported;
    VkFormatProperties3 properties3{};
    properties3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
    VkFormatProperties2 properties2{};
    properties2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
    properties2.pNext = &properties3;
    s.get(s.physical_device, format, &properties2);
    constexpr VkFormatFeatureFlags2 kNeeded = VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT |
                                              VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT;
    const VkFormatFeatureFlags2 features = properties3.optimalTilingFeatures;
    const bool supported = (features & kNeeded) == kNeeded;
    s.checked.emplace_back(format, supported);
    if (!supported)
      REXLOG_WARN("FSR: storage format {} lacks formatless storage access on this GPU (read {}, write {}); "
                  "FidelityFX's adapted shaders use it (VUID-vkCmdDispatch-OpTypeImage-07027/07028)",
                  uint32_t(format), bool(features & VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT),
                  bool(features & VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT));
    return supported;
  }

 private:
  struct State {
    std::mutex mutex;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    PFN_vkGetPhysicalDeviceFormatProperties2 get = nullptr;
    std::vector<std::pair<VkFormat, bool>> checked;
  };
  static State& state() {
    static State s;
    return s;
  }
};

// vkCreateImage for FidelityFX's backend: the storage formats checked first.
inline VkResult CreateFsrImage(PFN_vkCreateImage create, VkDevice device, const VkImageCreateInfo* info,
                               const VkAllocationCallbacks* allocator, VkImage* image) {
  if (!create)
    return VK_ERROR_INITIALIZATION_FAILED;
  if (info)
    for (VkFormat format : FsrStorageViewFormats(*info))
      FsrStorageFormats::Check(format);
  return create(device, info, allocator, image);
}

// Points the FSR storage format checks at the device (Vulkan 1.3 only).
inline void SetFsrStorageFormatDevice(VkInstance instance, PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                                      VkPhysicalDevice physical_device, uint32_t api_version) {
  const auto get = api_version >= VK_MAKE_API_VERSION(0, 1, 3, 0)
                       ? reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(
                             get_instance_proc_addr(instance, "vkGetPhysicalDeviceFormatProperties2"))
                       : nullptr;
  FsrStorageFormats::SetDevice(physical_device, get);
}

inline VkResult CreateFsrShaderModule(PFN_vkCreateShaderModule create, VkDevice device,
                                      const VkShaderModuleCreateInfo* info,
                                      const VkAllocationCallbacks* allocator,
                                      VkShaderModule* module) {
  if (!create)
    return VK_ERROR_INITIALIZATION_FAILED;
  if (!info || !info->pCode || info->codeSize % sizeof(uint32_t))
    return create(device, info, allocator, module);
  const std::span<const uint32_t> source(info->pCode, info->codeSize / sizeof(uint32_t));
  auto code = NormalizeFsrStorageImageFormats(source);
  auto expanded = ExpandFsrRgbImageWrites(code.empty() ? source : std::span<const uint32_t>(code));
  if (!expanded.empty()) {
    code = std::move(expanded);
    static std::atomic<bool> logged_rgb{false};
    if (!logged_rgb.exchange(true))
      REXLOG_INFO("FSR: Vulkan RGB storage writes include opaque alpha");
  }
  if (code.empty())
    return create(device, info, allocator, module);
  auto normalized = *info;
  normalized.pCode = code.data();
  normalized.codeSize = code.size() * sizeof(uint32_t);
  static std::atomic<bool> logged{false};
  if (!logged.exchange(true))
    REXLOG_INFO(
        "FSR: Vulkan non-atomic storage images use formatless reads/writes (coalesced types)");
  return create(device, &normalized, allocator, module);
}
}  // namespace rex::ui::vulkan
