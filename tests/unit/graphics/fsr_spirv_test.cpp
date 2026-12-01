#include <catch2/catch_test_macros.hpp>
#include <initializer_list>
#include <rex/ui/vulkan/fsr_spirv.h>

using rex::ui::vulkan::ExpandFsrRgbImageWrites;
using rex::ui::vulkan::FsrStorageFormats;
using rex::ui::vulkan::FsrStorageViewFormats;
using rex::ui::vulkan::NormalizeFsrStorageImageFormats;

namespace {
uint32_t g_format_queries = 0;
// Formatless reads and writes for RG16F only; writes alone for the rest.
VKAPI_ATTR void VKAPI_CALL FakeFormatProperties(VkPhysicalDevice, VkFormat format,
                                                VkFormatProperties2* properties) {
  ++g_format_queries;
  auto* properties3 = static_cast<VkFormatProperties3*>(properties->pNext);
  properties3->optimalTilingFeatures = VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT;
  if (format == VK_FORMAT_R16G16_SFLOAT)
    properties3->optimalTilingFeatures |= VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT;
}

std::vector<uint32_t> Module() {
  // Keep each SPIR-V instruction on one line.
  // clang-format off
  return {spv::MagicNumber, 0x00010300, 0, 5, 0,
          0x00020011, spv::CapabilityShader,
          0x00030016, 1, 32,     // float32 %1
          0x00040015, 2, 32, 0,  // uint32 %2
          0x00090019, 3, 1, spv::Dim2D, 0, 0, 0, 2, spv::ImageFormatRg32f,
          0x00090019, 4, 2, spv::Dim2D, 0, 0, 0, 2, spv::ImageFormatR32ui};
  // clang-format on
}
bool Contains(const std::vector<uint32_t>& code, std::initializer_list<uint32_t> words) {
  return std::search(code.begin(), code.end(), words.begin(), words.end()) != code.end();
}

// Complete compute module: two differently formatted storage images, loaded
// and passed to two helpers. Valid before and after format normalization.
std::vector<uint32_t> CoalescingModule() {
  // clang-format off
  return {spv::MagicNumber, 0x00010300, 0, 32, 0,
          0x00020011, spv::CapabilityShader,
          0x00020011, spv::CapabilityStorageImageExtendedFormats,
          0x0003000E, 0, 1,                          // Logical GLSL450
          0x0005000F, 5, 26, 0x6E69616D, 0,         // GLCompute %26 "main"
          0x00060010, 26, 17, 1, 1, 1,              // LocalSize 1 1 1
          0x00030005, 7, 0x72,                     // OpName %7 "r"
          0x00030005, 8, 0x6772,                   // OpName %8 "rg"
          0x00040047, 11, 34, 0,                   // DescriptorSet 0
          0x00040047, 11, 33, 0,                   // Binding 0
          0x00040047, 12, 34, 0,
          0x00040047, 12, 33, 1,
          0x00020013, 1,                           // void
          0x00030021, 2, 1,                        // () -> void
          0x00030016, 3, 32,                       // float32
          0x00040015, 4, 32, 0,                    // uint32
          0x00040017, 5, 4, 2,                     // uint2
          0x00040017, 6, 3, 4,                     // float4
          0x00090019, 7, 3, spv::Dim2D, 2, 0, 0, 2, spv::ImageFormatR32f,
          0x00090019, 8, 3, spv::Dim2D, 2, 0, 0, 2, spv::ImageFormatRg32f,
          0x00040020, 9, 0, 7,                     // UniformConstant pointers
          0x00040020, 10, 0, 8,
          0x0004003B, 9, 11, 0,                    // Image variables
          0x0004003B, 10, 12, 0,
          0x0004002B, 3, 13, 8,                    // Literal equals a removed type ID
          0x0004002B, 4, 14, 0,
          0x0005002C, 5, 15, 14, 14,               // uint2(0)
          0x0007002C, 6, 16, 13, 13, 13, 13,       // float4(value)
          0x00040021, 17, 1, 7,                    // (image R32f) -> void
          0x00040021, 18, 1, 8,                    // (image Rg32f) -> void
          0x00050036, 1, 20, 0, 17,
          0x00030037, 7, 21,                       // image parameter
          0x000200F8, 22,
          0x00040063, 21, 15, 16,                  // OpImageWrite
          0x000100FD,
          0x00010038,
          0x00050036, 1, 23, 0, 18,
          0x00030037, 8, 24,
          0x000200F8, 25,
          0x00040063, 24, 15, 16,
          0x000100FD,
          0x00010038,
          0x00050036, 1, 26, 0, 2,                 // main
          0x000200F8, 27,
          0x0004003D, 7, 28, 11,                   // OpLoad
          0x0004003D, 8, 29, 12,
          0x00050039, 1, 30, 20, 28,               // OpFunctionCall
          0x00050039, 1, 31, 23, 29,
          0x000100FD,
          0x00010038};
  // clang-format on
}

std::vector<uint32_t> RgbWriteModule() {
  const auto source = CoalescingModule();
  std::vector<uint32_t> result(source.begin(), source.begin() + 5);
  for (size_t at = 5; at < source.size(); at += source[at] >> 16) {
    const size_t start = result.size();
    result.insert(result.end(), source.begin() + at, source.begin() + at + (source[at] >> 16));
    if ((source[at] & 0xFFFF) == spv::OpTypeVector && source[at + 1] == 6)
      result[start + 3] = 3;
    if ((source[at] & 0xFFFF) == spv::OpConstantComposite && source[at + 2] == 16) {
      result[start] = 0x0006002C;
      result.pop_back();
    }
  }
  return result;
}

std::vector<uint32_t> AtomicImageModule() {
  const auto source = CoalescingModule();
  std::vector<uint32_t> result(source.begin(), source.begin() + 5);
  result[3] = 34;
  bool globals_added = false;
  for (size_t at = 5; at < source.size(); at += source[at] >> 16) {
    const uint32_t op = source[at] & 0xFFFF;
    if (op == spv::OpImageWrite && source[at + 1] == 24)
      continue;
    if (op == spv::OpFunction && !globals_added) {
      result.insert(result.end(), {0x00040020, 32, spv::StorageClassImage, 4});
      globals_added = true;
    }
    const size_t start = result.size();
    result.insert(result.end(), source.begin() + at, source.begin() + at + (source[at] >> 16));
    if (op == spv::OpTypeImage && source[at + 1] == 8) {
      result[start + 2] = 4;  // uint32 sampled type.
      result[start + 8] = spv::ImageFormatR32ui;
    }
    if (op == spv::OpLabel && source[at + 1] == 27)
      result.insert(result.end(), {0x0006003C, 32, 33, 12, 15, 14});
  }
  return result;
}
}  // namespace

TEST_CASE("FSR float and integer storage formats adapt without modifying the source",
          "[graphics][fsr]") {
  const auto original = Module();
  auto input = original;
  const auto result = NormalizeFsrStorageImageFormats(input);
  REQUIRE(input == original);
  REQUIRE_FALSE(result.empty());
  REQUIRE(std::equal(input.begin(), input.begin() + 5, result.begin()));
  REQUIRE(Contains(result, {0x00020011, spv::CapabilityStorageImageReadWithoutFormat}));
  REQUIRE(Contains(result, {0x00020011, spv::CapabilityStorageImageWriteWithoutFormat}));
  REQUIRE(Contains(result, {0x00090019, 3, 1, spv::Dim2D, 0, 0, 0, 2, spv::ImageFormatUnknown}));
  REQUIRE(Contains(result, {0x00090019, 4, 2, spv::Dim2D, 0, 0, 0, 2, spv::ImageFormatUnknown}));
  REQUIRE(NormalizeFsrStorageImageFormats(result).empty());
  input[13] = 1;  // Signed int32.
  input[31] = spv::ImageFormatRg32i;
  const auto signed_result = NormalizeFsrStorageImageFormats(input);
  REQUIRE(
      Contains(signed_result, {0x00090019, 4, 2, spv::Dim2D, 0, 0, 0, 2, spv::ImageFormatUnknown}));
}

TEST_CASE("FSR format adaptation rejects truncated instructions", "[graphics][fsr]") {
  auto input = Module();
  input.pop_back();
  REQUIRE(NormalizeFsrStorageImageFormats(input).empty());
  input = Module();
  input[7] = 0;
  REQUIRE(NormalizeFsrStorageImageFormats(input).empty());
  input = Module();
  input[0] = 0;
  REQUIRE(NormalizeFsrStorageImageFormats(input).empty());
}

TEST_CASE("FSR sampled textures and float image atomics keep their formats", "[graphics][fsr]") {
  auto input = Module();
  input[21] = 1;  // float image Sampled=1, not a storage image.
  input[30] = 1;  // uint image Sampled=1 too.
  REQUIRE(NormalizeFsrStorageImageFormats(input).empty());
  input = Module();
  input[3] = 10;
  input.insert(input.end(), {0x00040020, 5, spv::StorageClassImage, 1, 0x0006003C, 5, 6, 7, 8,
                             9});  // Float OpImageTexelPointer.
  REQUIRE(NormalizeFsrStorageImageFormats(input).empty());
}

TEST_CASE("FSR retains atomic image types while adapting other images", "[graphics][fsr]") {
  const auto input = AtomicImageModule();
  const auto result = NormalizeFsrStorageImageFormats(input);
  REQUIRE_FALSE(result.empty());
  REQUIRE(Contains(result, {0x00090019, 7, 3, spv::Dim2D, 2, 0, 0, 2, spv::ImageFormatUnknown}));
  REQUIRE(Contains(result, {0x00090019, 8, 4, spv::Dim2D, 2, 0, 0, 2, spv::ImageFormatR32ui}));
  REQUIRE(Contains(result, {0x0006003C, 32, 33, 12, 15, 14}));
  REQUIRE(NormalizeFsrStorageImageFormats(result).empty());
  std::vector<uint32_t> no_atomic(input.begin(), input.begin() + 5);
  for (size_t at = 5; at < input.size(); at += input[at] >> 16)
    if ((input[at] & 0xFFFF) != spv::OpImageTexelPointer)
      no_atomic.insert(no_atomic.end(), input.begin() + at, input.begin() + at + (input[at] >> 16));
  const auto plain = NormalizeFsrStorageImageFormats(no_atomic);
  REQUIRE(Contains(plain, {0x00090019, 8, 4, spv::Dim2D, 2, 0, 0, 2, spv::ImageFormatUnknown}));
}

TEST_CASE("FSR coalesces image types and dependent types without changing literals",
          "[graphics][fsr]") {
  const auto input = CoalescingModule();
  const auto result = NormalizeFsrStorageImageFormats(input);
  REQUIRE_FALSE(result.empty());
  REQUIRE(std::equal(input.begin(), input.begin() + 5, result.begin()));
  REQUIRE(Contains(result, {0x00090019, 7, 3, spv::Dim2D, 2, 0, 0, 2, spv::ImageFormatUnknown}));
  REQUIRE_FALSE(Contains(result, {0x00090019, 8}));
  REQUIRE_FALSE(Contains(result, {0x00040020, 10}));
  REQUIRE_FALSE(Contains(result, {0x00040021, 18}));
  REQUIRE(Contains(result, {0x0004003B, 9, 12, 0}));
  REQUIRE(Contains(result, {0x0004003D, 7, 29, 12}));
  REQUIRE(Contains(result, {0x00050036, 1, 23, 0, 17}));
  REQUIRE(Contains(result, {0x00030037, 7, 24}));
  REQUIRE(Contains(result, {0x00030005, 7, 0x6772}));
  REQUIRE(Contains(result, {0x0004002B, 3, 13, 8}));
  REQUIRE(NormalizeFsrStorageImageFormats(result).empty());
}

TEST_CASE("FSR leaves decorated merged types and recursive types alone", "[graphics][fsr]") {
  auto input = CoalescingModule();
  input.insert(input.begin() + 5, {0x00030047, 8, spv::DecorationRelaxedPrecision});
  REQUIRE(NormalizeFsrStorageImageFormats(input).empty());
  input = CoalescingModule();
  input.insert(input.begin() + 5, {0x00030027, 10, spv::StorageClassUniformConstant});
  REQUIRE(NormalizeFsrStorageImageFormats(input).empty());
}

TEST_CASE("FSR RGB storage writes preserve RGB and supply opaque alpha", "[graphics][fsr]") {
  const auto original = RgbWriteModule();
  const auto normalized = NormalizeFsrStorageImageFormats(original);
  REQUIRE_FALSE(normalized.empty());
  const auto result = ExpandFsrRgbImageWrites(normalized);
  REQUIRE_FALSE(result.empty());
  REQUIRE(result[3] == 36);
  REQUIRE(Contains(result, {0x00040017, 32, 3, 4}));  // New float4 type.
  REQUIRE(Contains(result, {0x0004002B, 3, 33, 0x3F800000}));
  REQUIRE(Contains(result, {0x00050050, 32, 34, 16, 33}));
  REQUIRE(Contains(result, {0x00040063, 21, 15, 34}));
  REQUIRE(Contains(result, {0x00050050, 32, 35, 16, 33}));
  REQUIRE(Contains(result, {0x00040063, 24, 15, 35}));
  REQUIRE(original == RgbWriteModule());
  REQUIRE(ExpandFsrRgbImageWrites(result).empty());
  REQUIRE(NormalizeFsrStorageImageFormats(result).empty());
}

TEST_CASE("FSR RGB expansion reuses declarations and leaves other writes alone",
          "[graphics][fsr]") {
  auto input = RgbWriteModule();
  size_t function = 5;
  while ((input[function] & 0xFFFF) != spv::OpFunction)
    function += input[function] >> 16;
  input.insert(input.begin() + function, {0x00040017, 32, 3, 4, 0x0004002B, 3, 33, 0x3F800000});
  input[3] = 34;
  const auto result = ExpandFsrRgbImageWrites(input);
  REQUIRE_FALSE(result.empty());
  REQUIRE(result[3] == 36);
  REQUIRE(result.size() == input.size() + 10);
  REQUIRE(ExpandFsrRgbImageWrites(CoalescingModule()).empty());  // Already float4.
  input = RgbWriteModule();
  for (size_t at = 5; at < input.size(); at += input[at] >> 16)
    if ((input[at] & 0xFFFF) == spv::OpTypeImage)
      input[at + 7] = 1;  // Sampled.
  REQUIRE(ExpandFsrRgbImageWrites(input).empty());
  input = RgbWriteModule();
  for (size_t at = 5; at < input.size(); at += input[at] >> 16)
    if ((input[at] & 0xFFFF) == spv::OpTypeImage)
      input[at + 2] = 4;  // Integer.
  REQUIRE(ExpandFsrRgbImageWrites(input).empty());
  input = RgbWriteModule();
  input.pop_back();
  input.back() = 0x00050038;  // Truncated instruction.
  REQUIRE(ExpandFsrRgbImageWrites(input).empty());
}

TEST_CASE("FSR storage format checks cover the storage view formats", "[graphics][fsr]") {
  VkImageCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  info.format = VK_FORMAT_R16G16_SFLOAT;
  info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
  REQUIRE(FsrStorageViewFormats(info).empty());
  info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
  REQUIRE(FsrStorageViewFormats(info) == std::vector<VkFormat>{VK_FORMAT_R16G16_SFLOAT});
  const VkFormat views[] = {VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R32_UINT};
  VkImageFormatListCreateInfo list{};
  list.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO;
  list.viewFormatCount = 2;
  list.pViewFormats = views;
  info.pNext = &list;
  REQUIRE(FsrStorageViewFormats(info).size() == 1);  // Not mutable: views use its format.
  info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
  REQUIRE(FsrStorageViewFormats(info) ==
          std::vector<VkFormat>{VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R32_UINT});
}

TEST_CASE("FSR storage format support is queried once per format", "[graphics][fsr]") {
  g_format_queries = 0;
  FsrStorageFormats::SetDevice(reinterpret_cast<VkPhysicalDevice>(uintptr_t(1)), FakeFormatProperties);
  REQUIRE(FsrStorageFormats::Check(VK_FORMAT_R16G16_SFLOAT));
  REQUIRE_FALSE(FsrStorageFormats::Check(VK_FORMAT_B10G11R11_UFLOAT_PACK32));
  REQUIRE_FALSE(FsrStorageFormats::Check(VK_FORMAT_B10G11R11_UFLOAT_PACK32));
  REQUIRE(g_format_queries == 2);
  // Without Vulkan 1.3 format properties nothing is known: nothing reported.
  FsrStorageFormats::SetDevice(VK_NULL_HANDLE, nullptr);
  REQUIRE(FsrStorageFormats::Check(VK_FORMAT_B10G11R11_UFLOAT_PACK32));
  REQUIRE(g_format_queries == 2);
}
