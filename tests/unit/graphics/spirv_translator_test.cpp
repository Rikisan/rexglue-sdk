/**
 * @file        graphics/spirv_translator_test.cpp
 * @brief       SPIR-V translator: forward-only control flow and stacked
 *              texture fetches
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/format/ucode.h>
#include <rex/graphics/pipeline/shader/spirv.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/graphics/xenos.h>
#include <rex/string/buffer.h>

REXCVAR_DECLARE(bool, spirv_forward_control_flow);

using namespace rex::graphics;

namespace {

// One control flow instruction: its first dword and the 16 bits of its second.
struct Cf {
  uint32_t dword_0;
  uint32_t dword_1;
};

Cf Exec(uint32_t address, uint32_t count, uint32_t sequence, bool end) {
  return {address | (count << 12) | (sequence << 16),
          uint32_t(end ? ucode::ControlFlowOpcode::kExecEnd : ucode::ControlFlowOpcode::kExec)
              << 12};
}

// A jump taken when bool constant bool_index equals condition.
Cf CondJmp(uint32_t target, uint32_t bool_index, bool condition) {
  return {target, (bool_index << 2) | (uint32_t(condition) << 10) |
                      (uint32_t(ucode::ControlFlowOpcode::kCondJmp) << 12)};
}

// Packs the control flow instructions in pairs (a nop pads an odd count),
// followed by the instruction slots (3 dwords each).
std::vector<uint32_t> Program(std::vector<Cf> cf, const std::vector<uint32_t>& instructions) {
  if (cf.size() & 1) {
    cf.push_back({0, 0});
  }
  std::vector<uint32_t> ucode;
  for (size_t i = 0; i < cf.size(); i += 2) {
    const Cf& a = cf[i];
    const Cf& b = cf[i + 1];
    ucode.push_back(a.dword_0);
    ucode.push_back((a.dword_1 & 0xFFFF) | (b.dword_0 << 16));
    ucode.push_back((b.dword_0 >> 16) | (b.dword_1 << 16));
  }
  ucode.insert(ucode.end(), instructions.begin(), instructions.end());
  return ucode;
}

// Translates a pixel shader; empty if the translation is not valid.
std::vector<uint8_t> TranslatePixelShader(const std::vector<uint32_t>& ucode) {
  SpirvShader shader(xenos::ShaderType::kPixel, 0, ucode.data(), ucode.size(),
                     std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader.AnalyzeUcode(ucode_disasm_buffer);
  SpirvShaderTranslator translator(SpirvShaderTranslator::Features(true), false, false, false);
  Shader::Translation* translation = shader.GetOrCreateTranslation(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(0)));
  if (!translator.TranslateAnalyzedShader(*translation) || !translation->is_valid()) {
    return {};
  }
  return translation->translated_binary();
}

// Counts the SPIR-V instructions with the opcode.
size_t CountSpirvOps(const std::vector<uint8_t>& binary, uint32_t opcode) {
  size_t word_count = binary.size() / sizeof(uint32_t);
  size_t count = 0;
  // The header is 5 words.
  for (size_t i = 5; i < word_count;) {
    uint32_t word;
    std::memcpy(&word, binary.data() + i * sizeof(uint32_t), sizeof(word));
    uint32_t instruction_word_count = word >> 16;
    if (!instruction_word_count) {
      break;
    }
    if ((word & 0xFFFF) == opcode) {
      ++count;
    }
    i += instruction_word_count;
  }
  return count;
}

constexpr uint32_t kOpLoopMerge = 246;
constexpr uint32_t kOpSwitch = 251;

// exec (slot 2); (b0) jmp 3; exec (slot 3); 3: exece (slot 4). Three empty ALU
// instructions.
std::vector<uint32_t> ForwardJumpProgram() {
  return Program({Exec(2, 1, 0, false), CondJmp(3, 0, true), Exec(3, 1, 0, false),
                  Exec(4, 1, 0, true)},
                 std::vector<uint32_t>(9, 0));
}

}  // namespace

// ReGPU 40c0f90 (NV25): a shader whose jumps all go forward runs its blocks in
// order, without the loop and program counter switch.
TEST_CASE("Forward-only control flow has no loop or switch", "[graphics][shader][spirv]") {
  REXCVAR_SET(spirv_forward_control_flow, true);
  std::vector<uint8_t> forward = TranslatePixelShader(ForwardJumpProgram());
  REQUIRE_FALSE(forward.empty());
  CHECK(CountSpirvOps(forward, kOpSwitch) == 0);

  REXCVAR_SET(spirv_forward_control_flow, false);
  std::vector<uint8_t> looped = TranslatePixelShader(ForwardJumpProgram());
  REXCVAR_SET(spirv_forward_control_flow, true);
  REQUIRE_FALSE(looped.empty());
  CHECK(CountSpirvOps(looped, kOpSwitch) == 1);
  CHECK(CountSpirvOps(forward, kOpLoopMerge) + 1 == CountSpirvOps(looped, kOpLoopMerge));
}

TEST_CASE("A backward jump keeps the loop", "[graphics][shader][spirv]") {
  REXCVAR_SET(spirv_forward_control_flow, true);
  // exec (slot 2); 1: exec (slot 3); (b0) jmp 1; exece (slot 4).
  std::vector<uint8_t> binary = TranslatePixelShader(
      Program({Exec(2, 1, 0, false), Exec(3, 1, 0, false), CondJmp(1, 0, true),
               Exec(4, 1, 0, true)},
              std::vector<uint32_t>(9, 0)));
  REQUIRE_FALSE(binary.empty());
  CHECK(CountSpirvOps(binary, kOpSwitch) == 1);
  CHECK(CountSpirvOps(binary, kOpLoopMerge) >= 1);
}

namespace {

// tfetch3D r1, r0.xyz, tf0 with the given volume filters, computed LOD and
// fetch constant 2D filters, in one exece.
std::vector<uint32_t> StackedFetchProgram(xenos::TextureFilter vol_filter) {
  constexpr uint32_t kFetchConst = uint32_t(xenos::TextureFilter::kUseFetchConst);
  uint32_t fetch[3];
  // Opcode, source r0, destination r1, fetch constant 0, source swizzle xyz.
  fetch[0] = uint32_t(ucode::FetchOpcode::kTextureFetch) | (1 << 12) | (0b10'01'00u << 26);
  // Destination swizzle xyzw, filters from the fetch constant, the volume
  // filters, computed LOD.
  fetch[1] = (0 | (1 << 3) | (2 << 6) | (3 << 9)) | (kFetchConst << 12) | (kFetchConst << 14) |
             (kFetchConst << 16) | (uint32_t(vol_filter) << 24) | (uint32_t(vol_filter) << 26) |
             (1u << 28);
  // 3D or stacked.
  fetch[2] = uint32_t(xenos::FetchOpDimension::k3DOrStacked) << 14;
  // One control flow pair, so the fetch is at slot 1 (sequence 0b01: fetch).
  return Program({Exec(1, 1, 0b01, true)}, {fetch[0], fetch[1], fetch[2]});
}

}  // namespace

// rexglue 545 (Z2): a stacked layer outside the stack with a clamp_z border
// mode is the border color, also for each layer of a linear filter between
// layers. The added code must translate for every volume filter choice.
TEST_CASE("Stacked texture fetches with layer filtering translate", "[graphics][shader][spirv]") {
  for (xenos::TextureFilter vol_filter :
       {xenos::TextureFilter::kPoint, xenos::TextureFilter::kLinear,
        xenos::TextureFilter::kUseFetchConst}) {
    CHECK_FALSE(TranslatePixelShader(StackedFetchProgram(vol_filter)).empty());
  }
}

namespace {

constexpr uint32_t kOpLabel = 248;
constexpr uint32_t kOpPhi = 245;
constexpr uint32_t kOpExtInst = 12;
constexpr uint32_t kGlslStd450NMax = 80;

// Whether every OpPhi names only blocks the module has (a parent the builder
// left out makes the module invalid).
bool PhiParentsAreLabels(const std::vector<uint8_t>& binary) {
  size_t word_count = binary.size() / sizeof(uint32_t);
  auto word = [&](size_t i) {
    uint32_t value;
    std::memcpy(&value, binary.data() + i * sizeof(uint32_t), sizeof(value));
    return value;
  };
  std::vector<uint32_t> labels;
  std::vector<uint32_t> parents;
  for (size_t i = 5; i < word_count;) {
    uint32_t instruction_word_count = word(i) >> 16;
    if (!instruction_word_count || i + instruction_word_count > word_count) {
      return false;
    }
    uint32_t opcode = word(i) & 0xFFFF;
    if (opcode == kOpLabel) {
      labels.push_back(word(i + 1));
    } else if (opcode == kOpPhi) {
      // Result type, result, then (value, parent) pairs.
      for (size_t j = i + 4; j < i + instruction_word_count; j += 2) {
        parents.push_back(word(j));
      }
    }
    i += instruction_word_count;
  }
  for (uint32_t parent : parents) {
    if (std::find(labels.begin(), labels.end(), parent) == labels.end()) {
      return false;
    }
  }
  return true;
}

// Counts OpExtInst of the GLSL.std.450 instruction (any set: the translator
// imports only GLSL.std.450).
size_t CountGlslExtInst(const std::vector<uint8_t>& binary, uint32_t instruction) {
  size_t word_count = binary.size() / sizeof(uint32_t);
  size_t count = 0;
  for (size_t i = 5; i < word_count;) {
    uint32_t first;
    std::memcpy(&first, binary.data() + i * sizeof(uint32_t), sizeof(first));
    uint32_t instruction_word_count = first >> 16;
    if (!instruction_word_count) {
      break;
    }
    if ((first & 0xFFFF) == kOpExtInst && instruction_word_count > 4) {
      uint32_t ext_instruction;
      std::memcpy(&ext_instruction, binary.data() + (i + 4) * sizeof(uint32_t),
                  sizeof(ext_instruction));
      count += ext_instruction == instruction;
    }
    i += instruction_word_count;
  }
  return count;
}

// One ALU instruction: the vector operation writes r1 (vector_mask), the
// scalar operation r2.x; every source is r0 with the identity swizzle.
std::vector<uint32_t> Alu(ucode::AluVectorOpcode vector_opcode, uint32_t vector_mask,
                          ucode::AluScalarOpcode scalar_opcode) {
  return {1u | (2u << 8) | (vector_mask << 16) | (0b0001u << 20) | (uint32_t(scalar_opcode) << 26),
          0u, (uint32_t(vector_opcode) << 24) | (0b111u << 29)};
}

// A pixel shader of one exece running the ALU instruction.
std::vector<uint32_t> AluProgram(const std::vector<uint32_t>& alu) {
  return Program({Exec(1, 1, 0, true)}, alu);
}

}  // namespace

// edge cc7d8c583, 8adec000a: max4 compares the lanes from W down (no NMax),
// cube doubles the major axis like mul, muls_prev2 takes its new condition.
// The semantics are checked on ShaderInterpreter (alu_reference_test.cpp);
// here every variant must translate to a module with valid OpPhi parents.
TEST_CASE("max4, cube and muls_prev2 translate", "[graphics][shader][spirv]") {
  for (uint32_t mask : {0b0001u, 0b0100u, 0b1111u}) {
    INFO("vector write mask " << mask);
    std::vector<uint8_t> max4 = TranslatePixelShader(
        AluProgram(Alu(ucode::AluVectorOpcode::kMax4, mask, ucode::AluScalarOpcode::kMulsPrev2)));
    REQUIRE_FALSE(max4.empty());
    CHECK(PhiParentsAreLabels(max4));
    CHECK(CountGlslExtInst(max4, kGlslStd450NMax) == 0);
    std::vector<uint8_t> cube = TranslatePixelShader(
        AluProgram(Alu(ucode::AluVectorOpcode::kCube, mask, ucode::AluScalarOpcode::kMulsPrev2)));
    REQUIRE_FALSE(cube.empty());
    CHECK(PhiParentsAreLabels(cube));
  }
}

// edge 97f2e93ae: a conditional jump after an exece is in a block control
// flow never reaches; the program counter OpPhi must not name it.
TEST_CASE("A jump after exece leaves no OpPhi parent out of the module",
          "[graphics][shader][spirv]") {
  REXCVAR_SET(spirv_forward_control_flow, false);
  // exece (slot 2); (b0) jmp 3; exec (slot 3); 3: exece (slot 4).
  std::vector<uint8_t> binary = TranslatePixelShader(
      Program({Exec(2, 1, 0, true), CondJmp(3, 0, true), Exec(3, 1, 0, false), Exec(4, 1, 0, true)},
              std::vector<uint32_t>(9, 0)));
  // And the same with the jump backward, which keeps the loop with forward
  // control flow on too.
  std::vector<uint8_t> backward = TranslatePixelShader(
      Program({Exec(2, 1, 0, false), Exec(3, 1, 0, true), CondJmp(1, 0, true), Exec(4, 1, 0, true)},
              std::vector<uint32_t>(9, 0)));
  REXCVAR_SET(spirv_forward_control_flow, true);
  REQUIRE_FALSE(binary.empty());
  CHECK(PhiParentsAreLabels(binary));
  REQUIRE_FALSE(backward.empty());
  CHECK(PhiParentsAreLabels(backward));
}

namespace {

// Translates a vertex shader; empty if the translation is not valid.
std::vector<uint8_t> TranslateVertexShader(const std::vector<uint32_t>& ucode) {
  SpirvShader shader(xenos::ShaderType::kVertex, 0, ucode.data(), ucode.size(),
                     std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader.AnalyzeUcode(ucode_disasm_buffer);
  SpirvShaderTranslator translator(SpirvShaderTranslator::Features(true), false, false, false);
  Shader::Translation* translation = shader.GetOrCreateTranslation(
      translator.GetDefaultVertexShaderModification(shader.GetDynamicAddressableRegisterCount(0)));
  if (!translator.TranslateAnalyzedShader(*translation) || !translation->is_valid()) {
    return {};
  }
  return translation->translated_binary();
}

}  // namespace

// edge 10e2b9646: a vertex shader's computed LOD without register gradients is
// that of zero gradients, which the register LOD doesn't bias, so the
// register LOD bit changes nothing there. In a pixel shader it still biases.
TEST_CASE("A vertex shader's computed LOD ignores the register LOD", "[graphics][shader][spirv]") {
  auto program = [](bool register_lod) {
    constexpr uint32_t kFetchConst = uint32_t(xenos::TextureFilter::kUseFetchConst);
    // tfetch2D r1, r0.xy, tf0: computed LOD, filters from the fetch constant.
    uint32_t fetch_0 = uint32_t(ucode::FetchOpcode::kTextureFetch) | (1 << 12) | (0b0100u << 26);
    uint32_t fetch_1 = (0 | (1 << 3) | (2 << 6) | (3 << 9)) | (kFetchConst << 12) |
                       (kFetchConst << 14) | (kFetchConst << 16) | (1u << 28) |
                       (uint32_t(register_lod) << 29);
    uint32_t fetch_2 = uint32_t(xenos::FetchOpDimension::k2D) << 14;
    return Program({Exec(1, 1, 0b01, true)}, {fetch_0, fetch_1, fetch_2});
  };
  std::vector<uint8_t> vertex_plain = TranslateVertexShader(program(false));
  std::vector<uint8_t> vertex_register = TranslateVertexShader(program(true));
  REQUIRE_FALSE(vertex_plain.empty());
  REQUIRE_FALSE(vertex_register.empty());
  CHECK(vertex_plain == vertex_register);
  std::vector<uint8_t> pixel_plain = TranslatePixelShader(program(false));
  std::vector<uint8_t> pixel_register = TranslatePixelShader(program(true));
  REQUIRE_FALSE(pixel_plain.empty());
  REQUIRE_FALSE(pixel_register.empty());
  CHECK(pixel_plain != pixel_register);
}

namespace {

constexpr uint32_t kOpUDiv = 134;

// A pixel shader exporting r0 to oC0 (so alpha to coverage is emitted),
// translated as the native renderer translates it at the draw resolution
// scale scale4 (in quarters), with the draw drawn at native resolution if
// `native_draw`.
std::vector<uint8_t> TranslateColorExport(uint32_t scale4, bool native_draw) {
  // max oC0, r0, r0: export (bit 15) to color 0, all components.
  const std::vector<uint32_t> ucode = Program(
      {Exec(1, 1, 0, true)}, {(1u << 15) | (0b1111u << 16), 0u,
                              (uint32_t(ucode::AluVectorOpcode::kMax) << 24) | (0b111u << 29)});
  SpirvShader shader(xenos::ShaderType::kPixel, 0, ucode.data(), ucode.size(), std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader.AnalyzeUcode(ucode_disasm_buffer);
  uint32_t whole_scale = (scale4 + 3) / 4;
  SpirvShaderTranslator translator(SpirvShaderTranslator::Features(true), true, true, false,
                                   whole_scale, whole_scale);
  translator.SetDrawResolutionScale4(scale4, scale4);
  SpirvShaderTranslator::Modification modification(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(0)));
  modification.pixel.resolution_scale_native = uint32_t(native_draw);
  Shader::Translation* translation = shader.GetOrCreateTranslation(modification.value);
  if (!translator.TranslateAnalyzedShader(*translation) || !translation->is_valid()) {
    return {};
  }
  return translation->translated_binary();
}

}  // namespace

// edge c34878339: with resolution scaling, every host pixel of a guest pixel
// takes that guest pixel's alpha to mask dither offset: the position is
// divided (x * 4 / scale4, for the native renderer's fractional scales too),
// once per axis, and not for a draw at native resolution.
TEST_CASE("Alpha to mask dithers per guest pixel at any resolution scale",
          "[graphics][shader][spirv]") {
  std::vector<uint8_t> unscaled = TranslateColorExport(4, false);
  REQUIRE_FALSE(unscaled.empty());
  CHECK(PhiParentsAreLabels(unscaled));
  const size_t base_divisions = CountSpirvOps(unscaled, kOpUDiv);
  for (uint32_t scale4 : {6u, 8u, 12u}) {
    INFO("scale4 " << scale4);
    std::vector<uint8_t> scaled = TranslateColorExport(scale4, false);
    REQUIRE_FALSE(scaled.empty());
    CHECK(PhiParentsAreLabels(scaled));
    CHECK(CountSpirvOps(scaled, kOpUDiv) == base_divisions + 2);
    std::vector<uint8_t> native_draw = TranslateColorExport(scale4, true);
    REQUIRE_FALSE(native_draw.empty());
    CHECK(CountSpirvOps(native_draw, kOpUDiv) == base_divisions);
  }
}

// edge 16d0a9e10, d8faca568, 6ce8a679e: the memory export conversions (NaN
// saturation, integer rounding, fixed-point normalization, float swap_rb)
// must translate in both stages (values in memexport_conversion_test.cpp).
TEST_CASE("Memory export translates", "[graphics][shader][spirv]") {
  // exece of one ALU instruction writing eM0 (export 33, all components).
  const std::vector<uint32_t> ucode = Program(
      {Exec(1, 1, 0, true)}, {33u | (1u << 15) | (0b1111u << 16), 0u,
                              (uint32_t(ucode::AluVectorOpcode::kMax) << 24) | (0b111u << 29)});
  std::vector<uint8_t> vertex = TranslateVertexShader(ucode);
  REQUIRE_FALSE(vertex.empty());
  CHECK(PhiParentsAreLabels(vertex));
  std::vector<uint8_t> pixel = TranslatePixelShader(ucode);
  REQUIRE_FALSE(pixel.empty());
  CHECK(PhiParentsAreLabels(pixel));
}

namespace {

// Upstream rexglue 02f0093e (BSD 3-Clause): the block that branches on whether
// a loop's count, extracted from its loop constant, is 0, and whether that
// block stores to the loop count or aL stack before branching.
struct LoopStartBranch {
  bool found = false;
  bool pushes_before_branch = false;
  bool pushes_anywhere = false;
};

std::string SpirvString(const std::vector<uint32_t>& words, size_t first, size_t end) {
  std::string name;
  for (size_t i = first; i < end; ++i) {
    for (uint32_t byte = 0; byte < 4; ++byte) {
      const char c = char((words[i] >> (byte * 8)) & 0xFF);
      if (!c) {
        return name;
      }
      name.push_back(c);
    }
  }
  return name;
}

LoopStartBranch FindLoopStartBranch(const std::vector<uint8_t>& binary) {
  constexpr uint32_t kOpName = 5;
  constexpr uint32_t kOpTypeInt = 21;
  constexpr uint32_t kOpConstant = 43;
  constexpr uint32_t kOpStore = 62;
  constexpr uint32_t kOpIEqual = 170;
  constexpr uint32_t kOpBitFieldUExtract = 203;
  constexpr uint32_t kOpLabel = 248;
  constexpr uint32_t kOpBranchConditional = 250;

  std::vector<uint32_t> words(binary.size() / sizeof(uint32_t));
  std::memcpy(words.data(), binary.data(), words.size() * sizeof(uint32_t));
  std::set<uint32_t> loop_stacks;
  std::set<uint32_t> uint_types;
  std::set<uint32_t> uint_zeros;
  std::set<uint32_t> extracts;
  std::set<uint32_t> count_is_zero;
  LoopStartBranch result;
  bool block_pushes = false;
  for (size_t i = 5; i < words.size();) {
    const uint32_t opcode = words[i] & 0xFFFF;
    const uint32_t count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpName) {
      const std::string name = SpirvString(words, i + 2, i + count);
      if (name == "xe_var_loop_count" || name == "xe_var_loop_address") {
        loop_stacks.insert(words[i + 1]);
      }
    } else if (opcode == kOpTypeInt && words[i + 3] == 0) {
      uint_types.insert(words[i + 1]);
    } else if (opcode == kOpConstant && count == 4 && uint_types.count(words[i + 1]) &&
               words[i + 3] == 0) {
      uint_zeros.insert(words[i + 2]);
    } else if (opcode == kOpBitFieldUExtract) {
      extracts.insert(words[i + 2]);
    } else if (opcode == kOpIEqual && extracts.count(words[i + 3]) &&
               uint_zeros.count(words[i + 4])) {
      count_is_zero.insert(words[i + 2]);
    } else if (opcode == kOpLabel) {
      block_pushes = false;
    } else if (opcode == kOpStore && loop_stacks.count(words[i + 1])) {
      block_pushes = true;
      result.pushes_anywhere = true;
    } else if (opcode == kOpBranchConditional && count_is_zero.count(words[i + 1])) {
      result.found = true;
      result.pushes_before_branch |= block_pushes;
    }
    i += count;
  }
  return result;
}

}  // namespace

// Upstream rexglue 02f0093e: a loop with a count of 0 is skipped before its
// count and aL are pushed (as in DXBC), or the outer loop would continue with
// the stacks shifted.
TEST_CASE("A loop start skips a loop with a count of 0 before it pushes the loop stacks",
          "[graphics][shader][spirv]") {
  // loop_start i0, L3 (cf 0); exec 2, 1 (cf 1); loop_end i0, L1 (cf 2);
  // exece 2, 0 (cf 3). One ALU instruction: max r0, r0, r0.
  Cf loop_start = {3, uint32_t(ucode::ControlFlowOpcode::kLoopStart) << 12};
  Cf loop_end = {1, uint32_t(ucode::ControlFlowOpcode::kLoopEnd) << 12};
  const std::vector<uint32_t> ucode =
      Program({loop_start, Exec(2, 1, 0, false), loop_end, Exec(2, 0, 0, true)},
              {0b1111u << 16, 0u, (uint32_t(ucode::AluVectorOpcode::kMax) << 24) | (0b111u << 29)});
  std::vector<uint8_t> pixel = TranslatePixelShader(ucode);
  REQUIRE_FALSE(pixel.empty());
  const LoopStartBranch branch = FindLoopStartBranch(pixel);
  REQUIRE(branch.found);
  CHECK(branch.pushes_anywhere);
  CHECK_FALSE(branch.pushes_before_branch);
}

namespace {

std::vector<uint8_t> TranslatePixelShaderWithVotes(const std::vector<uint32_t>& ucode,
                                                   bool subgroup_vote) {
  SpirvShader shader(xenos::ShaderType::kPixel, 0, ucode.data(), ucode.size(), std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader.AnalyzeUcode(ucode_disasm_buffer);
  SpirvShaderTranslator::Features features(true);
  features.subgroup_vote = subgroup_vote;
  SpirvShaderTranslator translator(features, false, false, false);
  Shader::Translation* translation = shader.GetOrCreateTranslation(
      translator.GetDefaultPixelShaderModification(shader.GetDynamicAddressableRegisterCount(0)));
  if (!translator.TranslateAnalyzedShader(*translation) || !translation->is_valid()) {
    return {};
  }
  return translation->translated_binary();
}

constexpr uint32_t kOpGroupNonUniformAll = 334;
constexpr uint32_t kOpGroupNonUniformAny = 335;

}  // namespace

// xenia-edge eb6c4d45d: with subgroup votes, a predicated exec runs for the
// whole subgroup if the predicate passes in any lane; without, per lane.
TEST_CASE("A predicated exec votes over the subgroup when votes are supported",
          "[graphics][shader][spirv]") {
  // (p0) exece of one ALU instruction (max r0, r0, r0).
  const Cf exec_predicated_end = {
      1u | (1u << 12), (1u << 10) | (uint32_t(ucode::ControlFlowOpcode::kCondExecPredEnd) << 12)};
  const std::vector<uint32_t> ucode =
      Program({exec_predicated_end},
              {0b1111u << 16, 0u, (uint32_t(ucode::AluVectorOpcode::kMax) << 24) | (0b111u << 29)});
  std::vector<uint8_t> voted = TranslatePixelShaderWithVotes(ucode, true);
  REQUIRE_FALSE(voted.empty());
  CHECK(CountSpirvOps(voted, kOpGroupNonUniformAny) == 1);
  CHECK(CountSpirvOps(voted, kOpGroupNonUniformAll) == 0);
  CHECK(PhiParentsAreLabels(voted));
  std::vector<uint8_t> per_lane = TranslatePixelShaderWithVotes(ucode, false);
  REQUIRE_FALSE(per_lane.empty());
  CHECK(CountSpirvOps(per_lane, kOpGroupNonUniformAny) == 0);
}
