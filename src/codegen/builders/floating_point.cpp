/**
 * @file        rexcodegen/builders/floating_point.cpp
 * @brief       PPC floating point instruction code generation
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "builder_context.h"
#include "helpers.h"

#include <initializer_list>
#include <string>
#include <vector>

#include <fmt/ranges.h>

namespace rex::codegen {

//=============================================================================
// Sign Manipulation
//=============================================================================
// fabs, fnabs, fneg, fmr (bit operations) and fcfid (integer source, a result
// never denormal) give the same result in either MXCSR mode: no flush switch.

bool build_fabs(BuilderContext& ctx) {
  ctx.println("\t{}.u64 = {}.u64 & ~0x8000000000000000;", ctx.f(ctx.insn.operands[0]),
              ctx.f(ctx.insn.operands[1]));
  return true;
}

bool build_fnabs(BuilderContext& ctx) {
  ctx.println("\t{}.u64 = {}.u64 | 0x8000000000000000;", ctx.f(ctx.insn.operands[0]),
              ctx.f(ctx.insn.operands[1]));
  return true;
}

bool build_fneg(BuilderContext& ctx) {
  ctx.println("\t{}.u64 = {}.u64 ^ 0x8000000000000000;", ctx.f(ctx.insn.operands[0]),
              ctx.f(ctx.insn.operands[1]));
  return true;
}

//=============================================================================
// Move and Conversion
//=============================================================================

bool build_fmr(BuilderContext& ctx) {
  ctx.println("\t{}.f64 = {}.f64;", ctx.f(ctx.insn.operands[0]), ctx.f(ctx.insn.operands[1]));
  return true;
}

bool build_fcfid(BuilderContext& ctx) {
  ctx.println("\t{}.f64 = double({}.s64);", ctx.f(ctx.insn.operands[0]),
              ctx.f(ctx.insn.operands[1]));
  return true;
}

bool build_fctid(BuilderContext& ctx) {
  ctx.emit_set_flush_mode(false);
  ctx.println("\t{}.s64 = rex::ppc::fp_to_int64({}.f64);", ctx.f(ctx.insn.operands[0]),
              ctx.f(ctx.insn.operands[1]));
  return true;
}

bool build_fctidz(BuilderContext& ctx) {
  ctx.emit_set_flush_mode(false);
  ctx.println("\t{}.s64 = rex::ppc::fp_to_int64_truncate({}.f64);", ctx.f(ctx.insn.operands[0]),
              ctx.f(ctx.insn.operands[1]));
  return true;
}

bool build_fctiw(BuilderContext& ctx) {
  ctx.emit_set_flush_mode(false);
  ctx.println("\t{}.s64 = rex::ppc::fp_to_int32({}.f64);", ctx.f(ctx.insn.operands[0]),
              ctx.f(ctx.insn.operands[1]));
  return true;
}

bool build_fctiwz(BuilderContext& ctx) {
  ctx.emit_set_flush_mode(false);
  ctx.println("\t{}.s64 = rex::ppc::fp_to_int32_truncate({}.f64);", ctx.f(ctx.insn.operands[0]),
              ctx.f(ctx.insn.operands[1]));
  return true;
}

bool build_frsp(BuilderContext& ctx) {
  ctx.emit_set_flush_mode(false);
  ctx.println("\t{}.f64 = double(float({}.f64));", ctx.f(ctx.insn.operands[0]),
              ctx.f(ctx.insn.operands[1]));
  return true;
}

//=============================================================================
// Comparison
//=============================================================================

bool build_fcmpu(BuilderContext& ctx) {
  ctx.emit_set_flush_mode(false);
  ctx.println("\t{}.compare({}.f64, {}.f64);", ctx.cr(ctx.insn.operands[0]),
              ctx.f(ctx.insn.operands[1]), ctx.f(ctx.insn.operands[2]));
  return true;
}

bool build_fcmpo(BuilderContext& ctx) {
  // fcmpo is identical to fcmpu for recompilation purposes.
  // The difference is that fcmpo sets FPSCR exception flags for SNaN operands,
  // which we don't need to emulate.
  return build_fcmpu(ctx);
}

//=============================================================================
// Addition
//=============================================================================

// fadd, fsub, fmul and fdiv, with the NaN results of rex::ppc::fp_nan_result.
static void emit_fp_double_arithmetic(BuilderContext& ctx, char op) {
  ctx.emit_set_flush_mode(false);
  const auto a = ctx.f(ctx.insn.operands[1]);
  const auto b = ctx.f(ctx.insn.operands[2]);
  ctx.println("\t{0}.f64 = rex::ppc::fp_nan_result({1}.f64 {3} {2}.f64, {1}.f64, {2}.f64);",
              ctx.f(ctx.insn.operands[0]), a, b, op);
}

bool build_fadd(BuilderContext& ctx) {
  emit_fp_double_arithmetic(ctx, '+');
  return true;
}

//=============================================================================
// FPRs known to be inside the single range
//=============================================================================

uint32_t NextFprSingleRange(uint32_t word, uint32_t known) {
  const uint32_t op = word >> 26;
  const uint32_t t = (word >> 21) & 31, a = (word >> 16) & 31, b = (word >> 11) & 31;
  const auto has = [known](uint32_t r) { return (known >> r) & 1; };
  const auto with = [known, t](bool in) { return (known & ~(1u << t)) | (uint32_t(in) << t); };
  switch (op) {
    case 16:                          // bc
    case 18:                          // b
      return (word & 1) ? 0 : known;  // A call: the callee may set any FPR.
    case 17:                          // sc
      return 0;
    case 19: {
      const uint32_t xo = (word >> 1) & 0x3FF;
      return ((xo == 16 || xo == 528) && (word & 1)) ? 0 : known;  // bclrl, bcctrl
    }
    case 48:  // lfs
    case 49:  // lfsu
      return with(true);
    case 50:  // lfd
    case 51:  // lfdu
      return with(false);
    case 31: {
      const uint32_t xo = (word >> 1) & 0x3FF;
      if (xo == 535 || xo == 567)  // lfsx, lfsux
        return with(true);
      if (xo == 599 || xo == 631)  // lfdx, lfdux
        return with(false);
      return known;  // No other primary 31 instruction writes an FPR.
    }
    case 59:
      // A result rounded to single or a NaN, except where fdivs and fsqrts
      // keep the double result: for an operand outside the single range.
      switch ((word >> 1) & 31) {
        case 20:  // fsubs
        case 21:  // fadds
        case 25:  // fmuls
        case 28:  // fmsubs
        case 29:  // fmadds
        case 30:  // fnmsubs
        case 31:  // fnmadds
          return with(true);
        case 18:  // fdivs
          return with(has(a) && has(b));
        case 22:  // fsqrts
          return with(has(b));
        default:  // fres and anything else
          return with(false);
      }
    case 63: {
      if ((word >> 1) & 16) {  // A-form (fdiv ... fnmadd, fsel, frsqrte): double
        return with(false);
      }
      switch ((word >> 1) & 0x3FF) {
        case 12:  // frsp
          return with(true);
        case 40:   // fneg
        case 72:   // fmr
        case 136:  // fnabs
        case 264:  // fabs
          return with(has(b));
        case 0:    // fcmpu
        case 32:   // fcmpo
        case 38:   // mtfsb1
        case 64:   // mcrfs
        case 70:   // mtfsb0
        case 134:  // mtfsfi
        case 711:  // mtfsf
          return known;
        default:  // mffs, fctiw, fctid, fcfid, ...
          return with(false);
      }
    }
    default:
      return known;  // Integer and VMX instructions write no FPR.
  }
}

// The test of a single-precision instruction's operands (FPR numbers) for one
// outside the single range (rex::ppc::fp_single_out_of_range_operand), those
// not known to be inside it (BuilderContext::fprSingleRange) first. Empty
// without single_denormal_operand_quirk or when every operand is known.
static std::string single_range_test(BuilderContext& ctx,
                                     std::initializer_list<uint32_t> registers) {
  if (!ctx.config().singleDenormalOperandQuirk) {
    return {};
  }
  std::vector<std::string> unknown, known;
  for (uint32_t r : registers) {
    ((ctx.fprSingleRange >> r) & 1 ? known : unknown).push_back(ctx.f(r) + ".f64");
  }
  if (unknown.empty()) {
    return {};
  }
  std::string test = "rex::ppc::fp_single_out_of_range_operand";
  if (!known.empty()) {
    test += fmt::format("<{}>", unknown.size());
  }
  unknown.insert(unknown.end(), known.begin(), known.end());
  return fmt::format("{}({})", test, fmt::join(unknown, ", "));
}

// The single-precision arithmetic of fadds, fsubs and fmuls: an operand
// outside the single range answers with the default QNaN and raises nothing,
// so the arithmetic of the other path is kept behind the branch
// (rex::ppc::fp_opaque). A NaN result keeps its whole double payload
// (rex::ppc::fp_single_result).
static void emit_fp_single_arithmetic(BuilderContext& ctx, char op) {
  ctx.emit_set_flush_mode(false);
  const auto a = ctx.f(ctx.insn.operands[1]);
  const auto b = ctx.f(ctx.insn.operands[2]);
  const std::string test = single_range_test(ctx, {ctx.insn.operands[1], ctx.insn.operands[2]});
  if (test.empty()) {
    ctx.println("\t{0}.f64 = rex::ppc::fp_single_result({1}.f64 {3} {2}.f64, {1}.f64, {2}.f64);",
                ctx.f(ctx.insn.operands[0]), a, b, op);
    return;
  }
  ctx.println(
      "\t{0}.f64 = {4} ? rex::ppc::kFpDefaultQNaN : rex::ppc::fp_single_result("
      "rex::ppc::fp_opaque({1}.f64) {3} {2}.f64, {1}.f64, {2}.f64);",
      ctx.f(ctx.insn.operands[0]), a, b, op, test);
}

bool build_fadds(BuilderContext& ctx) {
  emit_fp_single_arithmetic(ctx, '+');
  return true;
}

//=============================================================================
// Subtraction
//=============================================================================

bool build_fsub(BuilderContext& ctx) {
  emit_fp_double_arithmetic(ctx, '-');
  return true;
}

bool build_fsubs(BuilderContext& ctx) {
  emit_fp_single_arithmetic(ctx, '-');
  return true;
}

//=============================================================================
// Multiplication
//=============================================================================

bool build_fmul(BuilderContext& ctx) {
  emit_fp_double_arithmetic(ctx, '*');
  return true;
}

bool build_fmuls(BuilderContext& ctx) {
  emit_fp_single_arithmetic(ctx, '*');
  return true;
}

//=============================================================================
// Division
//=============================================================================

bool build_fdiv(BuilderContext& ctx) {
  emit_fp_double_arithmetic(ctx, '/');
  return true;
}

bool build_fdivs(BuilderContext& ctx) {
  // An operand outside the single range keeps the double quotient, not
  // rounded to single.
  ctx.emit_set_flush_mode(false);
  const auto a = ctx.f(ctx.insn.operands[1]);
  const auto b = ctx.f(ctx.insn.operands[2]);
  const std::string test = single_range_test(ctx, {ctx.insn.operands[1], ctx.insn.operands[2]});
  if (test.empty()) {
    ctx.println("\t{0}.f64 = rex::ppc::fp_single_result({1}.f64 / {2}.f64, {1}.f64, {2}.f64);",
                ctx.f(ctx.insn.operands[0]), a, b);
    return true;
  }
  ctx.println(
      "\t{0}.f64 = {3} ? {1}.f64 / {2}.f64 : rex::ppc::fp_single_result("
      "rex::ppc::fp_opaque({1}.f64) / {2}.f64, {1}.f64, {2}.f64);",
      ctx.f(ctx.insn.operands[0]), a, b, test);
  return true;
}

//=============================================================================
// Fused Multiply-Add
//=============================================================================

// D = +-(A * C +- B), with the NaN rules of rex::ppc::fp_madd_result: the
// first NaN operand in A, B, C order wins, and a negation never reaches a NaN.
// Operands are (D, A, C, B) in encoding order.
static void emit_fp_madd(BuilderContext& ctx, bool subtract, bool negate, bool single) {
  ctx.emit_set_flush_mode(false);
  const auto d = ctx.f(ctx.insn.operands[0]);
  const auto a = ctx.f(ctx.insn.operands[1]);
  const auto c = ctx.f(ctx.insn.operands[2]);
  const auto b = ctx.f(ctx.insn.operands[3]);
  // The single forms keep the multiply-add behind the branch of the operand
  // outside the single range (see emit_fp_single_arithmetic), and a NaN result
  // keeps its whole double payload (rex::ppc::fp_single_madd_result).
  const std::string test =
      single ? single_range_test(ctx,
                                 {ctx.insn.operands[1], ctx.insn.operands[2], ctx.insn.operands[3]})
             : std::string();
  const bool quirk = !test.empty();
  const auto result = fmt::format(
      "rex::ppc::{6}(rex::ppc::fp_fma({5}, {1}.f64, {2}{3}.f64), {0}.f64, "
      "{3}.f64, {1}.f64, {4})",
      a, c, subtract ? "-" : "", b, negate ? "true" : "false",
      quirk ? fmt::format("rex::ppc::fp_opaque({}.f64)", a) : fmt::format("{}.f64", a),
      single ? "fp_single_madd_result" : "fp_madd_result");
  if (quirk) {
    // An operand outside the single range answers with the default QNaN.
    ctx.println("\t{}.f64 = {} ? rex::ppc::kFpDefaultQNaN : {};", d, test, result);
  } else {
    ctx.println("\t{}.f64 = {};", d, result);
  }
}

bool build_fmadd(BuilderContext& ctx) {
  emit_fp_madd(ctx, false, false, false);
  return true;
}

bool build_fmadds(BuilderContext& ctx) {
  emit_fp_madd(ctx, false, false, true);
  return true;
}

bool build_fmsub(BuilderContext& ctx) {
  emit_fp_madd(ctx, true, false, false);
  return true;
}

bool build_fmsubs(BuilderContext& ctx) {
  emit_fp_madd(ctx, true, false, true);
  return true;
}

bool build_fnmadd(BuilderContext& ctx) {
  emit_fp_madd(ctx, false, true, false);
  return true;
}

bool build_fnmadds(BuilderContext& ctx) {
  emit_fp_madd(ctx, false, true, true);
  return true;
}

bool build_fnmsub(BuilderContext& ctx) {
  emit_fp_madd(ctx, true, true, false);
  return true;
}

bool build_fnmsubs(BuilderContext& ctx) {
  emit_fp_madd(ctx, true, true, true);
  return true;
}

//=============================================================================
// Reciprocal and Square Root
//=============================================================================

// The console's estimates, with the flags its FPU raises (rex::ppc::fp_fres,
// rex::ppc::fp_frsqrte; tables in rex/ppc/estimates.h).
bool build_fres(BuilderContext& ctx) {
  ctx.emit_set_flush_mode(false);
  ctx.println("\t{}.f64 = rex::ppc::fp_fres({}.f64);", ctx.f(ctx.insn.operands[0]),
              ctx.f(ctx.insn.operands[1]));
  return true;
}

bool build_frsqrte(BuilderContext& ctx) {
  ctx.emit_set_flush_mode(false);
  ctx.println("\t{}.f64 = rex::ppc::fp_frsqrte({}.f64);", ctx.f(ctx.insn.operands[0]),
              ctx.f(ctx.insn.operands[1]));
  return true;
}

// rex::ppc::fp_sqrt: the host instruction, not the C library's sqrt.
bool build_fsqrt(BuilderContext& ctx) {
  ctx.emit_set_flush_mode(false);
  ctx.println("\t{0}.f64 = rex::ppc::fp_nan_result(rex::ppc::fp_sqrt({1}.f64), {1}.f64);",
              ctx.f(ctx.insn.operands[0]), ctx.f(ctx.insn.operands[1]));
  return true;
}

bool build_fsqrts(BuilderContext& ctx) {
  // An operand outside the single range keeps the double root, not rounded
  // to single (a negative one: the default QNaN, not the host's).
  ctx.emit_set_flush_mode(false);
  const auto b = ctx.f(ctx.insn.operands[1]);
  const std::string test = single_range_test(ctx, {ctx.insn.operands[1]});
  if (test.empty()) {
    ctx.println("\t{0}.f64 = rex::ppc::fp_single_result(rex::ppc::fp_sqrt({1}.f64), {1}.f64);",
                ctx.f(ctx.insn.operands[0]), b);
    return true;
  }
  ctx.println(
      "\t{0}.f64 = {2} ? rex::ppc::fp_nan_result(rex::ppc::fp_sqrt({1}.f64), {1}.f64) : "
      "rex::ppc::fp_single_result(rex::ppc::fp_sqrt(rex::ppc::fp_opaque({1}.f64)), {1}.f64);",
      ctx.f(ctx.insn.operands[0]), b, test);
  return true;
}

//=============================================================================
// Selection
//=============================================================================

// A selection by the bits of A (rex::ppc::fp_select_nonnegative): fsel raises
// no exception, not even for an SNaN, and copies C or B as they are. No
// arithmetic, so no flush mode switch.
bool build_fsel(BuilderContext& ctx) {
  ctx.println("\t{}.u64 = rex::ppc::fp_select_nonnegative({}.f64) ? {}.u64 : {}.u64;",
              ctx.f(ctx.insn.operands[0]), ctx.f(ctx.insn.operands[1]),
              ctx.f(ctx.insn.operands[2]), ctx.f(ctx.insn.operands[3]));
  return true;
}

}  // namespace rex::codegen
