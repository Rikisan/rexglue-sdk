/**
 * @file        graphics/shader_regression_test.cpp
 * @brief       Offline translation of the titles' stored shaders, for
 *              before / after comparisons of translator changes
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Hidden (tag [.shader_regression]): it reads the titles' shader storage, so
// it runs only when asked, driven by memory/tools/shader_regression.py:
//
//   REX_SHADER_REGRESSION_JOBS  the job list the script wrote, one per line:
//                               <config> <v|p> <ucode hash> <modification|default> <.xsh path>
//   REX_SHADER_REGRESSION_OUT   the manifest written, one line per job:
//                               <config> <v|p> <ucode hash> <modification> <status> <xxh3> <size>
//                               status: ok, invalid (translation failed), missing (not in the
//                               .xsh), unstable (two translations differ)
//   REX_SHADER_REGRESSION_SPV   optional: a folder that receives every SPIR-V translation
//                               (<config>_<hash>_<modification>.spv) for spirv-val
//
// Configurations, as the backends construct their translators on a desktop
// GPU with every feature (RTX 4080):
//   native4, native6, native8  the native renderer (rexgpu-native, where the
//                              temporal upscalers and frame generation run):
//                              host render targets, native 2x MSAA, object motion
//                              capture, draw resolution scale 1x, 1.5x, 2x
//                              (Shaders::CreateTranslator);
//   vulkan                     the Vulkan xenos backend with host render targets;
//   dxbc                       the D3D12 xenos backend with host render targets,
//                              bindless (D3D12PipelineCache::Initialize).

#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/graphics/pipeline/shader/spirv.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/graphics/xenos.h>
#include <rex/hash.h>  // XXH3_64bits
#include <rex/platform.h>
#include <rex/string/buffer.h>

#if REX_PLATFORM_WIN32
#include <rex/graphics/pipeline/shader/dxbc.h>
#include <rex/graphics/pipeline/shader/dxbc_translator.h>
#endif

using namespace rex::graphics;

namespace {

struct StoredShader {
  bool pixel;
  std::vector<uint32_t> ucode;  // As stored: guest (big endian) byte order.
};

// <title>.xsh: 'XESH', the version (big endian), then per shader its ucode
// hash (u64), dword count (bits 0:30) and type (bit 31, pixel), and the
// microcode (include/rex/graphics/pipeline/shader/storage.h).
std::unordered_map<uint64_t, StoredShader> ReadShaderStorage(const std::filesystem::path& path) {
  std::unordered_map<uint64_t, StoredShader> shaders;
  std::ifstream file(path, std::ios::binary);
  std::vector<char> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  size_t offset = 8;
  while (offset + 12 <= data.size()) {
    uint64_t hash;
    uint32_t bits;
    std::memcpy(&hash, data.data() + offset, sizeof(hash));
    std::memcpy(&bits, data.data() + offset + 8, sizeof(bits));
    offset += 12;
    size_t dword_count = bits & 0x7FFFFFFF;
    if (offset + dword_count * 4 > data.size()) {
      break;  // Cut short by a crash of the title; the runtime stops here too.
    }
    StoredShader& shader = shaders[hash];
    shader.pixel = (bits >> 31) != 0;
    shader.ucode.resize(dword_count);
    std::memcpy(shader.ucode.data(), data.data() + offset, dword_count * 4);
    offset += dword_count * 4;
  }
  return shaders;
}

struct Result {
  std::string status;
  std::vector<uint8_t> binary;
};

class Translators {
 public:
  Result Translate(const std::string& config, const StoredShader& stored, uint64_t hash,
                   bool use_default_modification, uint64_t& modification) {
    xenos::ShaderType type = stored.pixel ? xenos::ShaderType::kPixel : xenos::ShaderType::kVertex;
#if REX_PLATFORM_WIN32
    if (config == "dxbc") {
      return TranslateWith<DxbcShader>(Dxbc(), type, stored, hash, use_default_modification,
                                       modification);
    }
#endif
    SpirvShaderTranslator* spirv = Spirv(config);
    if (!spirv) {
      return {"unknown-config", {}};
    }
    return TranslateWith<SpirvShader>(*spirv, type, stored, hash, use_default_modification,
                                      modification);
  }

 private:
  template <typename ShaderClass, typename TranslatorClass>
  static Result TranslateWith(TranslatorClass& translator, xenos::ShaderType type,
                              const StoredShader& stored, uint64_t hash,
                              bool use_default_modification, uint64_t& modification) {
    // Twice from scratch: a translation that depends on anything but its
    // inputs would make every comparison noise.
    Result results[2];
    for (Result& result : results) {
      ShaderClass shader(type, hash, stored.ucode.data(), stored.ucode.size(), std::endian::big);
      rex::string::StringBuffer ucode_disasm_buffer;
      shader.AnalyzeUcode(ucode_disasm_buffer);
      if (use_default_modification) {
        uint32_t register_count = shader.GetDynamicAddressableRegisterCount(63);
        modification = type == xenos::ShaderType::kPixel
                           ? translator.GetDefaultPixelShaderModification(register_count)
                           : translator.GetDefaultVertexShaderModification(register_count);
      }
      Shader::Translation* translation = shader.GetOrCreateTranslation(modification);
      if (!translator.TranslateAnalyzedShader(*translation) || !translation->is_valid()) {
        result.status = "invalid";
        continue;
      }
      result.status = "ok";
      result.binary = translation->translated_binary();
    }
    if (results[0].status != results[1].status || results[0].binary != results[1].binary) {
      results[0].status = "unstable";
    }
    return std::move(results[0]);
  }

  SpirvShaderTranslator* Spirv(const std::string& config) {
    std::unique_ptr<SpirvShaderTranslator>& translator = spirv_[config];
    if (translator) {
      return translator.get();
    }
    SpirvShaderTranslator::Features features(true);
    if (config == "vulkan") {
      translator = std::make_unique<SpirvShaderTranslator>(features, true, true, false);
    } else if (config.starts_with("native")) {
      uint32_t scale4 = uint32_t(std::atoi(config.c_str() + 6));
      if (scale4 < 4 || scale4 > 12) {
        spirv_.erase(config);
        return nullptr;
      }
      uint32_t whole_scale = (scale4 + 3) / 4;
      translator = std::make_unique<SpirvShaderTranslator>(features, true, true, false, whole_scale,
                                                           whole_scale, xenos::kEdramTileCount);
      translator->SetDrawResolutionScale4(scale4, scale4);
      translator->SetMotionCapture(true);
    } else {
      spirv_.erase(config);
      return nullptr;
    }
    return translator.get();
  }

#if REX_PLATFORM_WIN32
  DxbcShaderTranslator& Dxbc() {
    if (!dxbc_) {
      dxbc_ = std::make_unique<DxbcShaderTranslator>(
          rex::ui::GraphicsProvider::GpuVendorID::kNvidia, true, false, true, true);
    }
    return *dxbc_;
  }
  std::unique_ptr<DxbcShaderTranslator> dxbc_;
#endif
  std::map<std::string, std::unique_ptr<SpirvShaderTranslator>> spirv_;
};

std::string Env(const char* name) {
  const char* value = std::getenv(name);
  return value ? value : "";
}

}  // namespace

TEST_CASE("Stored title shaders translate as listed", "[.shader_regression]") {
  const std::string jobs_path = Env("REX_SHADER_REGRESSION_JOBS");
  const std::string out_path = Env("REX_SHADER_REGRESSION_OUT");
  const std::string spv_dir = Env("REX_SHADER_REGRESSION_SPV");
  REQUIRE_FALSE(jobs_path.empty());
  REQUIRE_FALSE(out_path.empty());
  if (!spv_dir.empty()) {
    std::filesystem::create_directories(spv_dir);
  }

  std::map<std::string, std::unordered_map<uint64_t, StoredShader>> storages;
  Translators translators;
  std::ifstream jobs(jobs_path);
  REQUIRE(jobs.good());
  std::ofstream out(out_path, std::ios::binary);
  REQUIRE(out.good());

  size_t job_count = 0, failed_count = 0;
  std::string line;
  while (std::getline(jobs, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    std::istringstream fields(line);
    std::string config, stage, hash_text, modification_text, xsh_path;
    fields >> config >> stage >> hash_text >> modification_text;
    std::getline(fields >> std::ws, xsh_path);
    if (!xsh_path.empty() && xsh_path.back() == '\r') {
      xsh_path.pop_back();
    }
    uint64_t hash = std::stoull(hash_text, nullptr, 16);
    bool use_default_modification = modification_text == "default";
    uint64_t modification =
        use_default_modification ? 0 : std::stoull(modification_text, nullptr, 16);

    auto storage_it = storages.find(xsh_path);
    if (storage_it == storages.end()) {
      storage_it = storages.emplace(xsh_path, ReadShaderStorage(xsh_path)).first;
    }
    Result result;
    auto shader_it = storage_it->second.find(hash);
    if (shader_it == storage_it->second.end() || shader_it->second.pixel != (stage == "p")) {
      result.status = "missing";
    } else {
      result = translators.Translate(config, shader_it->second, hash, use_default_modification,
                                     modification);
    }
    ++job_count;
    if (result.status != "ok") {
      ++failed_count;
    }
    uint64_t binary_hash =
        result.binary.empty() ? 0 : XXH3_64bits(result.binary.data(), result.binary.size());
    out << std::format("{} {} {:016X} {:016X} {} {:016X} {}\n", config, stage, hash, modification,
                       result.status, binary_hash, result.binary.size());
    if (!spv_dir.empty() && !result.binary.empty() && config != "dxbc") {
      std::ofstream spv(std::filesystem::path(spv_dir) /
                            std::format("{}_{:016X}_{:016X}.spv", config, hash, modification),
                        std::ios::binary);
      spv.write(reinterpret_cast<const char*>(result.binary.data()),
                std::streamsize(result.binary.size()));
    }
  }
  INFO(std::format("{} jobs, {} not ok (listed in the manifest)", job_count, failed_count));
  CHECK(job_count > 0);
}
