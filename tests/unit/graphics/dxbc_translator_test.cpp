/**
 * @file        graphics/dxbc_translator_test.cpp
 * @brief       Xenos microcode analysis and the DXBC translator on malformed
 *              microcode
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <cstdint>
#include <iterator>
#include <string>
#include <vector>

#include <rex/graphics/format/ucode.h>
#include <rex/graphics/pipeline/shader/dxbc.h>
#include <rex/graphics/pipeline/shader/dxbc_translator.h>
#include <rex/string/buffer.h>

using namespace rex::graphics;

// Found by shader_dxbc_fuzzer: the instruction range of an exec was read
// without checking it against the microcode size. The instructions past the
// end are skipped and the rest of the shader is used, as on a real title (FH1
// has such a pixel shader): the translation stays valid.
TEST_CASE("An exec past the end of the microcode is not read", "[graphics][shader]") {
  // One control flow pair, so one instruction slot: exece at slot 1, six ALU
  // instructions, then a nop.
  const uint32_t ucode[] = {
      1 | (6 << 12),
      uint32_t(ucode::ControlFlowOpcode::kExecEnd) << 12,
      0,
  };
  DxbcShader shader(xenos::ShaderType::kVertex, 0, ucode, std::size(ucode), std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader.AnalyzeUcode(ucode_disasm_buffer);

  DxbcShaderTranslator translator(rex::ui::GraphicsProvider::GpuVendorID::kNvidia, false, false);
  Shader::Translation* translation = shader.GetOrCreateTranslation(
      translator.GetDefaultVertexShaderModification(shader.GetDynamicAddressableRegisterCount(0)));
  CHECK(translator.TranslateAnalyzedShader(*translation));
  CHECK(translation->is_valid());
}

namespace {

// A vertex shader of one exece running a single fetch instruction at slot 1.
std::string DisassembleSingleFetch(uint32_t fetch_dword_0, uint32_t fetch_dword_1) {
  const uint32_t ucode[] = {
      1 | (1 << 12) | (0b01 << 16),
      uint32_t(ucode::ControlFlowOpcode::kExecEnd) << 12,
      0,
      fetch_dword_0,
      fetch_dword_1,
      0,
  };
  DxbcShader shader(xenos::ShaderType::kVertex, 0, ucode, std::size(ucode), std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader.AnalyzeUcode(ucode_disasm_buffer);
  return shader.ucode_disassembly();
}

}  // namespace

// Found by shader_dxbc_fuzzer: the disassembly formatted a null name.
TEST_CASE("A vertex fetch of an unnamed data format disassembles", "[graphics][shader]") {
  // vfetch_full (must_be_one set) with data format 1, which has no name.
  std::string disassembly = DisassembleSingleFetch(1 << 19, 1 << 16);
  CHECK(disassembly.find("DataFormat=1") != std::string::npos);
}

// Found by shader_dxbc_fuzzer: the memory export analysis followed control
// flow past the last control flow instruction.
TEST_CASE("Memory export analysis stops at the end of the control flow", "[graphics][shader]") {
  // exec (not the end) of one ALU instruction at slot 1, then a nop: control
  // flow falls through the nop past the program. The instruction writes eM0
  // (vector_dest 33, export_data, vector write mask xyzw).
  const uint32_t ucode[] = {
      1 | (1 << 12),
      uint32_t(ucode::ControlFlowOpcode::kExec) << 12,
      0,
      33 | (1 << 15) | (0b1111 << 16),
      0,
      0,
  };
  DxbcShader shader(xenos::ShaderType::kVertex, 0, ucode, std::size(ucode), std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader.AnalyzeUcode(ucode_disasm_buffer);
  CHECK(shader.memexport_eM_written() == 0b1);
  CHECK(shader.memexport_eM_potentially_written_before_end() == 0b1);
}

TEST_CASE("A fetch of an unknown opcode disassembles", "[graphics][shader]") {
  // Fetch opcode 2 is not defined.
  std::string disassembly = DisassembleSingleFetch(2, 0);
  CHECK(disassembly.find("tfetch_unknown") != std::string::npos);
}

TEST_CASE("Indexed constants preserve proof of direct camera reads", "[graphics][shader]") {
  for (uint32_t base : {0u, 62u, 252u}) {
    for (bool reads_last : {false, true}) {
      CAPTURE(base, reads_last);
      // Three vector adds: c[base]+c[base+1], c[base+2]+c[base+3]
      // (or c[base+2]+c[base+2]), c42[a0]+r0.
      // Dynamic addressing expands the translator's bitmap to all 256 constants,
      // but must not invent the missing last read or a direct read of c42.
      const uint32_t ucode[] = {
          1 | (3 << 12),
          uint32_t(ucode::ControlFlowOpcode::kExecEnd) << 12,
          0,
          0b1111 << 16,
          0,
          (base << 16) | ((base + 1) << 8) | (1 << 29),
          0b1111 << 16,
          0,
          ((base + 2) << 16) | ((base + (reads_last ? 3 : 2)) << 8) | (1 << 29),
          0b1111 << 16,
          (uint32_t(1) << 31) | (1 << 29),
          (42 << 16) | (1 << 30) | (1 << 29),
      };
      DxbcShader shader(xenos::ShaderType::kVertex, 0, ucode, std::size(ucode),
                        std::endian::native);
      rex::string::StringBuffer ucode_disasm_buffer;
      shader.AnalyzeUcode(ucode_disasm_buffer);

      CHECK(shader.constant_register_map().float_dynamic_addressing);
      CHECK(((shader.constant_register_map().float_bitmap[base >> 6] >> (base & 63)) & 1) == 1);
      CHECK(shader.ReadsFloatConstantsStatically(base, 3));
      CHECK(shader.ReadsFloatConstantsStatically(base, 4) == reads_last);
      CHECK_FALSE(shader.ReadsFloatConstantsStatically(42, 1));
      CHECK_FALSE(shader.ReadsFloatConstantsStatically(253, 4));
      CHECK_FALSE(shader.ReadsFloatConstantsStatically(UINT32_MAX, 4));
      CHECK_FALSE(shader.ReadsFloatConstantsStatically(0, UINT32_MAX));
      CHECK(shader.ReadsFloatConstantsStatically(256, 0));
      CHECK_FALSE(shader.ReadsFloatConstantsStatically(257, 0));
      shader.AnalyzeUcode(ucode_disasm_buffer);
      CHECK(shader.ReadsFloatConstantsStatically(base, 4) == reads_last);
    }
  }
}

// rexglue 545 (Z2): a stacked layer outside the stack with a clamp_z border
// mode is the border color, also for each layer of a linear filter between
// layers. The added code must translate for every volume filter choice, with
// bindful and bindless resources.
TEST_CASE("Stacked texture fetches with layer filtering translate to DXBC", "[graphics][shader]") {
  constexpr uint32_t kFetchConst = uint32_t(xenos::TextureFilter::kUseFetchConst);
  for (xenos::TextureFilter vol_filter :
       {xenos::TextureFilter::kPoint, xenos::TextureFilter::kLinear,
        xenos::TextureFilter::kUseFetchConst}) {
    // exece of one fetch at slot 1 (sequence 0b01), then a nop: tfetch3D r1,
    // r0.xyz, tf0 with the volume filters, computed LOD, other filters from the
    // fetch constant.
    const uint32_t ucode[] = {
        1 | (1 << 12) | (0b01 << 16),
        uint32_t(ucode::ControlFlowOpcode::kExecEnd) << 12,
        0,
        uint32_t(ucode::FetchOpcode::kTextureFetch) | (1 << 12) | (0b10'01'00u << 26),
        (0 | (1 << 3) | (2 << 6) | (3 << 9)) | (kFetchConst << 12) | (kFetchConst << 14) |
            (kFetchConst << 16) | (uint32_t(vol_filter) << 24) | (uint32_t(vol_filter) << 26) |
            (1u << 28),
        uint32_t(xenos::FetchOpDimension::k3DOrStacked) << 14,
    };
    for (bool bindless : {false, true}) {
      DxbcShader shader(xenos::ShaderType::kPixel, 0, ucode, std::size(ucode),
                        std::endian::native);
      rex::string::StringBuffer ucode_disasm_buffer;
      shader.AnalyzeUcode(ucode_disasm_buffer);
      DxbcShaderTranslator translator(rex::ui::GraphicsProvider::GpuVendorID::kNvidia, bindless,
                                      false);
      Shader::Translation* translation = shader.GetOrCreateTranslation(
          translator.GetDefaultPixelShaderModification(
              shader.GetDynamicAddressableRegisterCount(0)));
      CHECK(translator.TranslateAnalyzedShader(*translation));
      CHECK(translation->is_valid());
    }
  }
}

namespace {

// Translates to DXBC with the default modification; empty if not valid.
std::vector<uint8_t> TranslateDxbc(xenos::ShaderType type, const uint32_t* ucode,
                                   size_t dword_count) {
  DxbcShader shader(type, 0, ucode, dword_count, std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader.AnalyzeUcode(ucode_disasm_buffer);
  DxbcShaderTranslator translator(rex::ui::GraphicsProvider::GpuVendorID::kNvidia, true, false);
  uint32_t register_count = shader.GetDynamicAddressableRegisterCount(0);
  Shader::Translation* translation = shader.GetOrCreateTranslation(
      type == xenos::ShaderType::kPixel
          ? translator.GetDefaultPixelShaderModification(register_count)
          : translator.GetDefaultVertexShaderModification(register_count));
  if (!translator.TranslateAnalyzedShader(*translation) || !translation->is_valid()) {
    return {};
  }
  return translation->translated_binary();
}

}  // namespace

// edge cc7d8c583, 8adec000a: max4 compares the lanes from W down, cube doubles
// the major axis like mul, muls_prev2 takes its new condition (semantics in
// alu_reference_test.cpp). Every variant must translate.
TEST_CASE("max4, cube and muls_prev2 translate to DXBC", "[graphics][shader]") {
  for (auto vector_opcode : {ucode::AluVectorOpcode::kMax4, ucode::AluVectorOpcode::kCube}) {
    for (uint32_t mask : {0b0001u, 0b0100u, 0b1111u}) {
      INFO("vector opcode " << uint32_t(vector_opcode) << ", write mask " << mask);
      // exece of one ALU instruction at slot 1: the vector operation writes
      // r1, muls_prev2 writes r2.x; every source is r0.
      const uint32_t ucode[] = {
          1 | (1 << 12),
          uint32_t(ucode::ControlFlowOpcode::kExecEnd) << 12,
          0,
          1u | (2u << 8) | (mask << 16) | (0b0001u << 20) |
              (uint32_t(ucode::AluScalarOpcode::kMulsPrev2) << 26),
          0u,
          (uint32_t(vector_opcode) << 24) | (0b111u << 29),
      };
      CHECK_FALSE(TranslateDxbc(xenos::ShaderType::kPixel, ucode, std::size(ucode)).empty());
    }
  }
}

// edge 10e2b9646: a vertex shader's computed LOD without register gradients is
// that of zero gradients, which the register LOD doesn't bias, so the
// register LOD bit changes nothing there. In a pixel shader it still biases.
TEST_CASE("A vertex shader's computed LOD ignores the register LOD in DXBC", "[graphics][shader]") {
  constexpr uint32_t kFetchConst = uint32_t(xenos::TextureFilter::kUseFetchConst);
  auto translate = [&](xenos::ShaderType type, bool register_lod) {
    // exece of tfetch2D r1, r0.xy, tf0 at slot 1: computed LOD, filters from
    // the fetch constant.
    const uint32_t ucode[] = {
        1 | (1 << 12) | (0b01 << 16),
        uint32_t(ucode::ControlFlowOpcode::kExecEnd) << 12,
        0,
        uint32_t(ucode::FetchOpcode::kTextureFetch) | (1 << 12) | (0b0100u << 26),
        (0 | (1 << 3) | (2 << 6) | (3 << 9)) | (kFetchConst << 12) | (kFetchConst << 14) |
            (kFetchConst << 16) | (1u << 28) | (uint32_t(register_lod) << 29),
        uint32_t(xenos::FetchOpDimension::k2D) << 14,
    };
    return TranslateDxbc(type, ucode, std::size(ucode));
  };
  std::vector<uint8_t> vertex_plain = translate(xenos::ShaderType::kVertex, false);
  std::vector<uint8_t> vertex_register = translate(xenos::ShaderType::kVertex, true);
  REQUIRE_FALSE(vertex_plain.empty());
  CHECK(vertex_plain == vertex_register);
  std::vector<uint8_t> pixel_plain = translate(xenos::ShaderType::kPixel, false);
  std::vector<uint8_t> pixel_register = translate(xenos::ShaderType::kPixel, true);
  REQUIRE_FALSE(pixel_plain.empty());
  CHECK(pixel_plain != pixel_register);
}
