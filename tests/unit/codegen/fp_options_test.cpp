/**
 * @file        codegen/fp_options_test.cpp
 * @brief       Codegen options for scalar floating point
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>
#include <vector>

#include <rex/codegen/analyze.h>
#include <rex/codegen/binary_view.h>
#include <rex/codegen/codegen_context.h>
#include <rex/codegen/function_graph.h>
#include <rex/system/module.h>

using namespace rex::codegen;

namespace {

constexpr uint32_t kText = 0x82000000;
constexpr uint32_t kPdata = 0x82018000;

// fadds f1,f2,f3; fmuls f1,f2,f3; fdivs f1,f2,f3; fmadds f1,f2,f3,f4;
// fsqrts f1,f2; blr
const std::vector<uint32_t> kWords = {0xEC22182A, 0xEC2200F2, 0xEC221824,
                                      0xEC2220FA, 0xEC20102C, 0x4E800020};

std::vector<uint8_t> BigEndian(const std::vector<uint32_t>& words) {
  std::vector<uint8_t> bytes;
  for (uint32_t w : words) {
    bytes.push_back(static_cast<uint8_t>(w >> 24));
    bytes.push_back(static_cast<uint8_t>(w >> 16));
    bytes.push_back(static_cast<uint8_t>(w >> 8));
    bytes.push_back(static_cast<uint8_t>(w));
  }
  return bytes;
}

class SingleFpModule : public rex::runtime::Module {
 public:
  explicit SingleFpModule(const std::vector<uint32_t>& words) : Module(nullptr) {
    text_ = BigEndian(words);
    pdata_ = BigEndian({kText, (static_cast<uint32_t>(words.size()) << 8) | (1u << 30)});
    binary_sections_ = {
        {".text", kText, static_cast<uint32_t>(text_.size()), text_.data(), true, false},
        {".pdata", kPdata, static_cast<uint32_t>(pdata_.size()), pdata_.data(), false, false},
    };
  }
  const std::string& name() const override { return name_; }
  bool is_executable() const override { return true; }
  uint32_t base_address() const override { return kText; }
  uint32_t image_size() const override { return 0x20000; }
  uint32_t entry_point() const override { return kText; }
  uint32_t exception_directory_address() const override { return kPdata; }
  uint32_t exception_directory_size() const override {
    return static_cast<uint32_t>(pdata_.size());
  }

 private:
  std::string name_{"single_fp"};
  std::vector<uint8_t> text_, pdata_;
};

std::string Emit(RecompilerConfig config, const std::vector<uint32_t>& words = kWords) {
  SingleFpModule module(words);
  FunctionConfig fn;
  fn.size = static_cast<uint32_t>(words.size() * 4);
  config.functions[kText] = fn;
  auto ctx = CodegenContext::Create(BinaryView::fromModule(module), std::move(config));
  REQUIRE(Analyze(ctx).has_value());
  const auto* node = ctx.graph.getFunction(kText);
  REQUIRE(node != nullptr);
  return node->emitCpp(EmitContext{ctx.binary(), ctx.Config(), ctx.graph});
}

size_t Count(const std::string& text, const std::string& what) {
  size_t n = 0;
  for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1))
    ++n;
  return n;
}

}  // namespace

TEST_CASE("single_denormal_operand_quirk decides the single range operand checks",
          "[codegen][fp]") {
  RecompilerConfig quirk;
  const std::string checked = Emit(quirk);
  INFO(checked);
  CHECK(Count(checked, "fp_single_out_of_range_operand(") == 5);
  // Every result is rounded to single, a NaN kept whole, either way.
  CHECK(Count(checked, "fp_single_result(") + Count(checked, "fp_single_madd_result(") == 5);
  CHECK(Count(checked, "double(float(") == 0);

  RecompilerConfig plain;
  plain.singleDenormalOperandQuirk = false;
  const std::string unchecked = Emit(plain);
  INFO(unchecked);
  CHECK(Count(unchecked, "fp_single_out_of_range_operand(") == 0);
  CHECK(Count(unchecked, "fp_opaque(") == 0);
  CHECK(Count(unchecked, "fp_single_result(") + Count(unchecked, "fp_single_madd_result(") == 5);
  CHECK(Count(unchecked, "double(float(") == 0);
}

// lfs f2,0(r3); lfs f3,4(r3); fadds f1,f2,f3; fmuls f4,f1,f5; fmr f6,f4;
// fsqrts f7,f6; lfd f2,8(r3); fadds f8,f2,f3; blr
const std::vector<uint32_t> kKnownWords = {0xC0430000, 0xC0630004, 0xEC22182A,
                                           0xEC810172, 0xFCC02090, 0xECE0302C,
                                           0xC8430008, 0xED02182A, 0x4E800020};

TEST_CASE("Operands known to be inside the single range are not tested", "[codegen][fp]") {
  const std::string code = Emit(RecompilerConfig{}, kKnownWords);
  INFO(code);
  // fadds f1: both loaded with lfs; fsqrts f7: f6 copies fmuls's result.
  CHECK(Count(code, "fp_single_out_of_range_operand(") == 0);
  // fmuls f4: f5 unknown, f1 known; fadds f8: f2 reloaded with lfd, f3 known.
  CHECK(Count(code, "fp_single_out_of_range_operand<1>(") == 2);
  CHECK(Count(code, "fp_opaque(") == 2);
  CHECK(Count(code, "fp_single_result(") == 4);
  CHECK(Count(code, "<1>(ctx.f5.f64, ctx.f1.f64)") + Count(code, "<1>(f5.f64, f1.f64)") == 1);
  CHECK(Count(code, "<1>(ctx.f2.f64, ctx.f3.f64)") + Count(code, "<1>(f2.f64, f3.f64)") == 1);
}

// vrefp v1,v2; vrsqrtefp v1,v2; vexptefp v1,v2; vlogefp v1,v2;
// vaddfp v1,v2,v3; vsubfp v1,v2,v3; vmaddfp v1,v2,v4,v3; vnmsubfp v1,v2,v4,v3;
// vmaxfp v1,v2,v3; vminfp v1,v2,v3; blr
const std::vector<uint32_t> kVectorFpWords = {0x1020110A, 0x1020114A, 0x1020118A, 0x102011CA,
                                              0x1022180A, 0x1022184A, 0x1022192E, 0x1022192F,
                                              0x10221C0A, 0x10221C4A, 0x4E800020};

TEST_CASE("host_vector_math_functions decides which functions get the host math",
          "[codegen][vmx]") {
  // Not listed (the default): the console's forms, no flag read.
  const std::string exact = Emit(RecompilerConfig{}, kVectorFpWords);
  INFO(exact);
  CHECK(Count(exact, "vhost") == 0);
  CHECK(Count(exact, "_or_host") == 0);
  CHECK(Count(exact, "vec_estimate<rex::ppc::estimate_reciprocal>(") == 1);
  CHECK(Count(exact, "vec_estimate<rex::ppc::estimate_reciprocal_sqrt>(") == 1);
  CHECK(Count(exact, "rex::ppc::vec_arith_result(") == 2);
  CHECK(Count(exact, "rex::ppc::vec_madd(") == 1);
  CHECK(Count(exact, "rex::ppc::vec_nmsub(") == 1);
  CHECK(Count(exact, "rex::ppc::vec_max(") == 1);
  CHECK(Count(exact, "rex::ppc::vec_min(") == 1);

  // Listed: the flag read once on entry, passed to every helper with a host form.
  RecompilerConfig listed;
  listed.hostVectorMathFunctions.insert(kText);
  const std::string host = Emit(listed, kVectorFpWords);
  INFO(host);
  CHECK(Count(host, "const bool vhost = rex::ppc::vec_estimate_host.load(") == 1);
  CHECK(Count(host, "vec_estimate_or_host<rex::ppc::estimate_reciprocal>(") == 1);
  CHECK(Count(host, "vec_estimate_or_host<rex::ppc::estimate_reciprocal_sqrt>(") == 1);
  CHECK(Count(host, "rex::ppc::vec_arith_result_or_host(") == 2);
  CHECK(Count(host, "rex::ppc::vec_madd_or_host(") == 1);
  CHECK(Count(host, "rex::ppc::vec_nmsub_or_host(") == 1);
  CHECK(Count(host, "rex::ppc::vec_max_or_host(") == 1);
  CHECK(Count(host, "rex::ppc::vec_min_or_host(") == 1);
  CHECK(Count(host, ", vhost))") == 8);
  // vexptefp and vlogefp have no host form.
  CHECK(Count(host, "vec_estimate<rex::ppc::estimate_pow2>(") == 1);
  CHECK(Count(host, "vec_estimate<rex::ppc::estimate_log2>(") == 1);

  // Another function listed: this one is as the default.
  RecompilerConfig other;
  other.hostVectorMathFunctions.insert(kText + 0x100);
  CHECK(Emit(other, kVectorFpWords) == exact);
}
