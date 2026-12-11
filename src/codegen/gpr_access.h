/**
 * @file        codegen/gpr_access.h
 * @brief       Which GPRs an instruction reads and writes
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <string>

namespace rex::codegen {

// The GPRs an instruction reads and writes, from the table the caller-register
// analysis uses (caller_registers.cpp). One bit per register.
struct GprAccess {
  // The disassembler knows the word. Otherwise every other field is 0.
  bool decoded = false;
  // Registers read. An operand the table does not list as written counts as
  // read, so this is never short.
  uint32_t reads = 0;
  // Registers the table lists as written. An instruction the table does not
  // list writes none here.
  uint32_t writes = 0;
  // writes, plus the first operand of an instruction the table does not list
  // (other than a GPR store) when that operand names a GPR: a write the table
  // misses is taken as a write. For checks that must not miss one.
  uint32_t may_write = 0;
  // The disassembler's mnemonic, empty when not decoded.
  std::string mnemonic;
};

// word is the instruction in host order, address its guest address.
GprAccess GprAccessOf(uint32_t word, uint32_t address);

}  // namespace rex::codegen
