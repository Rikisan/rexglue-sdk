/**
 * @file        rexcodegen/internal/config.h
 * @brief       Recompiler configuration types
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <toml++/toml.hpp>

#include <rex/codegen/function_graph.h>  // For JumpTable

namespace rex::codegen {

struct MidAsmHook {
  std::string name;
  std::vector<std::string> registers;

  bool ret = false;
  bool returnOnTrue = false;
  bool returnOnFalse = false;

  uint32_t jumpAddress = 0;
  uint32_t jumpAddressOnTrue = 0;
  uint32_t jumpAddressOnFalse = 0;

  bool afterInstruction = false;
};

// Unified function/chunk configuration
// A "chunk" is simply a function entry with a non-zero parent field
struct FunctionConfig {
  uint32_t size = 0;    // Explicit size in bytes (mutually exclusive with end)
  uint32_t end = 0;     // End address, exclusive (mutually exclusive with size)
  std::string name;     // Custom symbol name (empty = auto-generate sub_XXXXXXXX)
  uint32_t parent = 0;  // Parent function address (0 = standalone, non-zero = chunk)

  // Keep non-volatiles in ctx instead of localizing them. Marks an MSVC SEH
  // funclet, which reads the registers its owner left live and would see a zero
  // from a local. Callers sync their localized copies across the call site.
  bool shareRegisters = false;

  // Get effective size (prefers size over end)
  uint32_t getSize(uint32_t address) const {
    return size ? size : (end > address ? end - address : 0);
  }
  // Returns true if this is a discontinuous chunk belonging to a parent function
  bool isChunk() const { return parent != 0; }
};

// Section info for analysis output
struct SectionInfo {
  std::string name;
  uint64_t address = 0;
  uint64_t size = 0;
  std::string flags;  // "rx", "rw", "r" etc.
};

// Function entry for analysis output
struct FunctionEntry {
  uint64_t address = 0;
  uint64_t size = 0;
  std::string name;  // optional, defaults to "sub_XXXXXXXX"
};

struct RecompilerConfig {
  // === Required user-provided fields ===
  std::string projectName = "rex";  ///< Project name for output files
  std::string filePath;             ///< Path to XEX/ELF file
  std::string outDirectoryPath;     ///< Output directory for generated code
  std::string templateDir;          ///< Optional custom template directory for overrides

  /// Every TOML that fed this config, in load order. LoadFromTable() gets a
  /// parsed table, so a manifest-embedded entry omits the manifest itself.
  std::vector<std::string> loadedFiles;
  /// Unknown keys and wrong TOML node types, including included files.
  std::vector<std::string> keyWarnings;

  // === Code generation options (optional) ===
  bool skipLr = false;
  bool ctrAsLocalVariable = false;
  bool xerAsLocalVariable = false;
  bool reservedRegisterAsLocalVariable = false;
  bool skipMsr = false;
  /// An interrupts-off section that is one atomic read-modify-write runs
  /// without the global lock (`lock_free_reservations`; ReIGlue 0470).
  bool lockFreeReservations = true;
  /// vmsum3fp128 / vmsum4fp128 through the fast float64 sum (vec_msum3_fast),
  /// 1 ulp off the console in most cases, instead of the console's fixed point
  /// sum (`fast_dot_products`; docs/codegen-vector-math.md).
  bool fastDotProducts = false;
  bool crRegistersAsLocalVariables = false;
  bool nonArgumentRegistersAsLocalVariables = false;
  bool nonVolatileRegistersAsLocalVariables = false;
  /// r14-r31 only (f14-f31 and the VMX non-volatiles stay in ctx, so floating-
  /// point code keeps its ordering against FPSCR mode changes).
  bool nonVolatileGprsAsLocalVariables = false;
  /// r0, r2, r11 and r12 only (f0 and v32-v63, which non_argument_as_local
  /// localizes too, stay in ctx for the same reason).
  bool nonArgumentGprsAsLocalVariables = false;
  /// Every VMX register as a local in a function with no calls, no scalar
  /// floating point and no mtvscr: copied from ctx at entry (after setting
  /// the vector flush mode, which nothing in the function changes), back to
  /// ctx at every return, so ctx ends as without it (`vmx_leaf_as_local`).
  bool vmxLeafAsLocal = false;
  /// With registers as locals: every function reading one its caller set
  /// (before any path of its own sets it) becomes share_registers by itself.
  bool autoShareRegisters = true;
  /// Scalar FP code runs in the VMX MXCSR too (denormals flushed): no mode
  /// switches between FPU and VMX code, no denormal assists on the host.
  bool fpuFlushDenormals = false;
  /// FPSCR's FR, FI and FPRF set by every floating-point arithmetic
  /// instruction and FPCC by compares, as on Xenon (mffs reads them). Costs
  /// two host status register accesses and a classification per instruction.
  bool fpscrResultBits = false;
  /// Xenon's single-precision arithmetic with a double operand outside the
  /// single range, below 2^-149 (denormals included) or from 2^128 up (fadds,
  /// fsubs, fmuls and the single multiply-adds answer with the default QNaN;
  /// fdivs and fsqrts keep the double result): checked on every such
  /// instruction (rex::ppc::fp_single_out_of_range_operand). false drops the
  /// check: the instruction rounds as any other. The name is kept for the
  /// TOML key single_denormal_operand_quirk. About 7.5 % fewer
  /// instructions in FP-heavy code (docs/codegen-performance.md).
  bool singleDenormalOperandQuirk = true;
  bool generateExceptionHandlers = false;  ///< Generate SEH exception handler wrappers
  /// Functions (entry addresses) whose vector float math is the host's while
  /// the runtime flag rex::ppc::vec_estimate_host is set
  /// (`host_vector_math_functions`): vrefp / vrsqrtefp as the exact 1/x and
  /// 1/sqrt(x); the multiply-adds, add, subtract, multiply, max and min without
  /// the console's NaN and tiny-result handling. Every other function keeps the
  /// console's math whatever the flag (docs/codegen-performance.md).
  std::unordered_set<uint32_t> hostVectorMathFunctions;

  // === Analysis tuning (optional) ===
  uint32_t maxJumpExtension = 65536;  ///< Max bytes to extend function for jump table targets
  uint32_t dataRegionThreshold = 16;  ///< Consecutive invalid instructions to mark as data region
  uint32_t largeFunctionThreshold = 1048576;  ///< 1MB - warn if function exceeds this size

  // Optional override for DLL module flag. If unset, the orchestrator infers
  // from the module's position in the manifest (entrypoint = false, modules = true).
  std::optional<bool> isDll;

  // === Manual overrides ===
  std::unordered_map<uint32_t, FunctionConfig> functions;  ///< Function/chunk configuration
  std::unordered_map<uint32_t, JumpTable> switchTables;
  std::unordered_map<uint32_t, MidAsmHook> midAsmHooks;
  // TOML keys longjmp_address / setjmp_address: an address, or an array of
  // every address the title calls it at (a second copy of the CRT's, or the
  // incremental linker's thunks to it; upstream rexglue PR #599). The scalar
  // is the first; the sets hold the others.
  uint32_t longJmpAddress = 0;
  uint32_t setJmpAddress = 0;
  std::unordered_set<uint32_t> longJmpAddresses;
  std::unordered_set<uint32_t> setJmpAddresses;

  bool isLongJmp(uint32_t address) const {
    return address != 0 && (address == longJmpAddress || longJmpAddresses.contains(address));
  }
  bool isSetJmp(uint32_t address) const {
    return address != 0 && (address == setJmpAddress || setJmpAddresses.contains(address));
  }

  // === rexcrt: CRT function address overrides ===
  // Maps function name -> guest address (e.g. "CreateFileA" -> 0x8248B780)
  // Parsed from [rexcrt] TOML table. Codegen generates rexcrt_<Name> entries.
  std::unordered_map<std::string, uint32_t> rexcrtFunctions;

  // === User hints (merged with analysis results in AnalysisState) ===
  std::unordered_map<uint32_t, uint32_t> invalidInstructionHints;  ///< addr -> size
  std::unordered_set<uint32_t>
      knownIndirectCallHints;  ///< bctr addresses that are vtable/computed calls
  std::vector<uint32_t> exceptionHandlerFuncHints;  ///< Additional exception handler addresses

  /**
   * Load configuration from a TOML file.
   *
   * Supports an optional `includes` array for layered config. Paths in
   * `includes` resolve relative to the including file's directory.  Merge
   * semantics: scalars last-wins, keyed tables additive (same key = last
   * wins), arrays-of-tables deduplicated by primary key, sets additive.
   *
   * @param configFilePath Path to the TOML config file
   * @return true on success, false on error (parse failure, circular
   *         include, depth exceeded)
   */
  bool Load(const std::string_view& configFilePath);

  /**
   * Load configuration from an in-memory TOML table (e.g. an inline binary
   * entry inside a manifest). Includes referenced from the table resolve
   * relative to `base_dir`. Same merge semantics as Load().
   */
  bool LoadFromTable(const toml::table& tbl, const std::filesystem::path& base_dir);

  /// Validation result containing warnings and errors.
  struct ValidationResult {
    bool valid = true;                  ///< true if no errors (warnings OK)
    std::vector<std::string> warnings;  ///< Non-fatal issues
    std::vector<std::string> errors;    ///< Fatal issues that block codegen

    explicit operator bool() const { return valid; }
  };

  /**
   * Validate the loaded configuration.
   * Checks address alignment, required fields, and sanity constraints.
   * @return ValidationResult with warnings and errors
   */
  ValidationResult Validate() const;
};

}  // namespace rex::codegen
