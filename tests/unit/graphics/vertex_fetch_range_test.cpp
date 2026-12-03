/**
 * @file        graphics/vertex_fetch_range_test.cpp
 * @brief       Vertex buffer requests narrowed to the indices a draw fetches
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
#include <cstring>
#include <iterator>
#include <memory>

#include <rex/graphics/format/ucode.h>
#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/graphics/register_file.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/xenos.h>
#include <rex/string/buffer.h>

using namespace rex::graphics;

namespace {

// A vertex fetch from fetch constant 0 (const_index_sel 0) into r1 with index
// register src_reg.x, stride 4 words.
void VertexFetch(uint32_t* dwords, uint32_t src_reg, bool mini, int32_t offset_words,
                 uint32_t mini_const_index) {
  // Opcode 0 (vertex fetch), source register, destination r1, must_be_one, the
  // constant index (a vfetch_mini's own is ignored by the hardware).
  dwords[0] = (src_reg << 5) | (1 << 12) | (1 << 19) | ((mini ? mini_const_index : 0) << 20);
  // Destination swizzle xyzw, 4 x 32-bit float, mini.
  dwords[1] = (0 | (1 << 3) | (2 << 6) | (3 << 9)) |
              (uint32_t(xenos::VertexFormat::k_32_32_32_32_FLOAT) << 16) |
              (uint32_t(mini) << 30);
  // Stride 4 words (ignored for a mini), the offset.
  dwords[2] = 4 | ((uint32_t(offset_words) & 0x7FFFFF) << 8);
}

// exece of a vfetch_full at offset 0 and a vfetch_mini at offset 2 (from the
// constant index bits 5 in the mini), indexed by r<index_reg>.x.
std::unique_ptr<Shader> FullAndMiniShader(uint32_t index_reg) {
  uint32_t ucode[9] = {};
  // One control flow pair: exece of 2 fetches at slot 1 (sequence 0b0101).
  ucode[0] = 1 | (2 << 12) | (0b0101 << 16);
  ucode[1] = uint32_t(ucode::ControlFlowOpcode::kExecEnd) << 12;
  VertexFetch(ucode + 3, index_reg, false, 0, 0);
  VertexFetch(ucode + 6, index_reg, true, 2, 5);
  auto shader = std::make_unique<Shader>(xenos::ShaderType::kVertex, 0, ucode, std::size(ucode),
                                         std::endian::native);
  rex::string::StringBuffer ucode_disasm_buffer;
  shader->AnalyzeUcode(ucode_disasm_buffer);
  return shader;
}

std::unique_ptr<RegisterFile> AutoIndexDraw(uint32_t first_index, uint32_t count,
                                            uint32_t min_index, uint32_t max_index) {
  auto regs = std::make_unique<RegisterFile>();
  std::memset(regs->values, 0, sizeof(regs->values));
  reg::VGT_DRAW_INITIATOR initiator = {};
  initiator.source_select = xenos::SourceSelect::kAutoIndex;
  initiator.num_indices = count;
  (*regs)[reg::VGT_DRAW_INITIATOR::register_index] = initiator.value;
  (*regs)[reg::VGT_INDX_OFFSET::register_index] = first_index;
  (*regs)[reg::VGT_MIN_VTX_INDX::register_index] = min_index;
  (*regs)[reg::VGT_MAX_VTX_INDX::register_index] = max_index;
  return regs;
}

constexpr uint32_t kBufferStart = 0x1000;
constexpr uint32_t kBufferLength = 0x10000;

}  // namespace

// xenia-edge 0f0f6c3a4 (Z8): the vfetch_mini reads through the vfetch_full's
// fetch constant, so it is one binding with both elements.
TEST_CASE("A vfetch_mini is filed under the vfetch_full's fetch constant", "[graphics][shader]") {
  auto shader = FullAndMiniShader(0);
  REQUIRE(shader->vertex_bindings().size() == 1);
  const Shader::VertexBinding& binding = shader->vertex_bindings()[0];
  CHECK(binding.fetch_constant == 0);
  REQUIRE(binding.attributes.size() == 2);
  CHECK(binding.attributes[0].fetched_with_initial_r0_x);
  CHECK(binding.attributes[1].fetched_with_initial_r0_x);
}

TEST_CASE("An auto-indexed draw requests the elements of its indices", "[graphics][draw]") {
  auto shader = FullAndMiniShader(0);
  // Indices 5 to 14, elements of 4 words: words 20 (full) to 14 * 4 + 2 + 4
  // (the mini's element of the last index).
  auto regs = AutoIndexDraw(5, 10, 0, 0xFFFFFF);
  uint32_t start = kBufferStart, length = kBufferLength;
  draw_util::GetVertexFetchReadRange(*regs, *shader, Shader::HostVertexShaderType::kVertex, 0,
                                     start, length);
  CHECK(start == kBufferStart + 20 * 4);
  CHECK(length == (14 * 4 + 2 + 4 - 20) * 4);

  // The clamp range limits them further.
  regs = AutoIndexDraw(5, 10, 7, 9);
  start = kBufferStart;
  length = kBufferLength;
  draw_util::GetVertexFetchReadRange(*regs, *shader, Shader::HostVertexShaderType::kVertex, 0,
                                     start, length);
  CHECK(start == kBufferStart + 7 * 4 * 4);
  CHECK(length == (9 * 4 + 2 + 4 - 7 * 4) * 4);
}

TEST_CASE("Vertex fetch ranges stay whole where the index is not known",
          "[graphics][draw]") {
  auto check_whole = [](const Shader& shader, const RegisterFile& regs,
                        Shader::HostVertexShaderType host_vertex_shader_type) {
    uint32_t start = kBufferStart, length = kBufferLength;
    draw_util::GetVertexFetchReadRange(regs, shader, host_vertex_shader_type, 0, start, length);
    CHECK(start == kBufferStart);
    CHECK(length == kBufferLength);
  };
  auto shader = FullAndMiniShader(0);
  // Indexed by r1.x, not the vertex index.
  check_whole(*FullAndMiniShader(1), *AutoIndexDraw(5, 10, 0, 0xFFFFFF),
              Shader::HostVertexShaderType::kVertex);
  // A tessellation domain shader starts with other values in r0.
  check_whole(*shader, *AutoIndexDraw(5, 10, 0, 0xFFFFFF),
              Shader::HostVertexShaderType::kTriangleDomainCPIndexed);
  // The minimum above the maximum, and bits past the 24-bit fields.
  check_whole(*shader, *AutoIndexDraw(5, 10, 9, 7), Shader::HostVertexShaderType::kVertex);
  check_whole(*shader, *AutoIndexDraw(5, 10, 0, 0xFFFFFFFF),
              Shader::HostVertexShaderType::kVertex);
}
