/**
 * @file        codegen/jump_table_test.cpp
 * @brief       Jump table bounds, entry widths and the end of an unbounded table
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * Several cases follow the tests of upstream rexglue 5f7e1d4b and aeaeaddb.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include <rex/codegen/binary_view.h>
#include <rex/codegen/function_scanner.h>
#include <rex/system/module.h>

#include "codegen/decoded_binary.h"
#include "codegen/jump_table_bounds.h"
#include "codegen/ppc/instruction.h"

using namespace rex::codegen;

namespace {

constexpr uint32_t kText = 0x82000000;

// Encodings (host order).
constexpr uint32_t Cmplwi(uint32_t cr, uint32_t ra, uint32_t imm) {
  return (10u << 26) | (cr << 23) | (ra << 16) | (imm & 0xFFFF);
}
constexpr uint32_t Cmpwi(uint32_t cr, uint32_t ra, int32_t imm) {
  return (11u << 26) | (cr << 23) | (ra << 16) | (static_cast<uint32_t>(imm) & 0xFFFF);
}
constexpr uint32_t Bc(uint32_t bo, uint32_t bi, uint32_t from, uint32_t to) {
  return (16u << 26) | (bo << 21) | (bi << 16) | ((to - from) & 0xFFFC);
}
// One CR bit of crN: LT 0, GT 1, EQ 2.
constexpr uint32_t Bgt(uint32_t cr, uint32_t from, uint32_t to) {
  return Bc(12, cr * 4 + 1, from, to);
}
constexpr uint32_t Ble(uint32_t cr, uint32_t from, uint32_t to) {
  return Bc(4, cr * 4 + 1, from, to);
}
constexpr uint32_t Bge(uint32_t cr, uint32_t from, uint32_t to) {
  return Bc(4, cr * 4 + 0, from, to);
}
constexpr uint32_t Beq(uint32_t cr, uint32_t from, uint32_t to) {
  return Bc(12, cr * 4 + 2, from, to);
}
constexpr uint32_t Bgtlr(uint32_t cr) {
  return (19u << 26) | (12u << 21) | ((cr * 4 + 1) << 16) | (16u << 1);
}
constexpr uint32_t B(uint32_t from, uint32_t to) {
  return (18u << 26) | ((to - from) & 0x03FFFFFC);
}
constexpr uint32_t Bl(uint32_t from, uint32_t to) {
  return B(from, to) | 1;
}
constexpr uint32_t Rlwinm(uint32_t ra, uint32_t rs, uint32_t sh, uint32_t mb, uint32_t me) {
  return (21u << 26) | (rs << 21) | (ra << 16) | (sh << 11) | (mb << 6) | (me << 1);
}
constexpr uint32_t Slwi(uint32_t ra, uint32_t rs, uint32_t n) {
  return Rlwinm(ra, rs, n, 0, 31 - n);
}
constexpr uint32_t Clrlwi(uint32_t ra, uint32_t rs, uint32_t n) {
  return Rlwinm(ra, rs, 0, n, 31);
}
constexpr uint32_t Lis(uint32_t rd, uint32_t imm) {
  return (15u << 26) | (rd << 21) | (imm & 0xFFFF);
}
constexpr uint32_t Addi(uint32_t rd, uint32_t ra, uint32_t imm) {
  return (14u << 26) | (rd << 21) | (ra << 16) | (imm & 0xFFFF);
}
constexpr uint32_t Lwz(uint32_t rd, uint32_t d, uint32_t ra) {
  return (32u << 26) | (rd << 21) | (ra << 16) | (d & 0xFFFF);
}
constexpr uint32_t Stw(uint32_t rs, uint32_t d, uint32_t ra) {
  return (36u << 26) | (rs << 21) | (ra << 16) | (d & 0xFFFF);
}
constexpr uint32_t X(uint32_t xo, uint32_t rt, uint32_t ra, uint32_t rb) {
  return (31u << 26) | (rt << 21) | (ra << 16) | (rb << 11) | (xo << 1);
}
constexpr uint32_t Lwzx(uint32_t rd, uint32_t ra, uint32_t rb) {
  return X(23, rd, ra, rb);
}
constexpr uint32_t Lhzx(uint32_t rd, uint32_t ra, uint32_t rb) {
  return X(279, rd, ra, rb);
}
constexpr uint32_t Add(uint32_t rd, uint32_t ra, uint32_t rb) {
  return X(266, rd, ra, rb);
}
constexpr uint32_t Mr(uint32_t ra, uint32_t rs) {
  return X(444, rs, ra, rs);
}
constexpr uint32_t Mtctr(uint32_t rs) {
  return (31u << 26) | (rs << 21) | (9u << 16) | (467u << 1);
}
constexpr uint32_t Mtxer(uint32_t rs) {
  return (31u << 26) | (rs << 21) | (1u << 16) | (467u << 1);
}
constexpr uint32_t kBctr = 0x4E800420;
constexpr uint32_t kBlr = 0x4E800020;
constexpr uint32_t kNop = 0x60000000;

static_assert(Mtctr(0) == 0x7C0903A6);
static_assert(Cmplwi(6, 11, 20) == 0x2B0B0014);
static_assert(Mr(11, 3) == 0x7C6B1B78);

// Words from kText, decoded one by one.
struct Code {
  std::vector<uint32_t> words;
  std::vector<ppc::Instruction> insns;

  uint32_t at(size_t index) const { return kText + static_cast<uint32_t>(index) * 4; }

  JumpTableBound Bound(uint8_t index_reg, uint32_t max_entries = 512) {
    insns.clear();
    for (size_t i = 0; i < words.size(); ++i)
      insns.push_back(ppc::decode_instruction(at(i), words[i]));
    const InsnFetch fetch = [this](uint32_t address) -> const ppc::Instruction* {
      if (address < kText || address >= at(insns.size()))
        return nullptr;
      return &insns[(address - kText) / 4];
    };
    // The bctr is the last word.
    return FindJumpTableBound(fetch, at(words.size() - 1), kText, index_reg, 64, max_entries);
  }
};

// The dispatch of an absolute table indexed by r11, after `prefix`: 6 words.
// Its targets are not read here.
Code WithDispatch(std::vector<uint32_t> prefix) {
  Code code;
  code.words = std::move(prefix);
  code.words.insert(code.words.end(), {Lis(12, 0x8200), Slwi(0, 11, 2), Addi(12, 12, 0x1000),
                                       Lwzx(0, 12, 0), Mtctr(0), kBctr});
  return code;
}

constexpr uint32_t kOutside = kText + 0x800;  // a default case past the bctr

}  // namespace

TEST_CASE("A branch on greater than gives a jump table one entry more than the immediate",
          "[codegen][jump_table]") {
  auto code = WithDispatch({Cmplwi(6, 11, 20), Bgt(6, kText + 4, kOutside)});
  const JumpTableBound bound = code.Bound(11);
  CHECK(bound.found);
  CHECK(bound.from_compare);
  CHECK(bound.entries == 21);
}

TEST_CASE("A branch on greater or equal gives as many entries as the immediate",
          "[codegen][jump_table]") {
  auto code = WithDispatch({Cmplwi(6, 11, 20), Bge(6, kText + 4, kOutside)});
  CHECK(code.Bound(11).entries == 20);
  auto zero = WithDispatch({Cmplwi(6, 11, 0), Bge(6, kText + 4, kOutside)});
  CHECK_FALSE(zero.Bound(11).found);
}

TEST_CASE("A branch over the branch to the default case bounds a jump table",
          "[codegen][jump_table]") {
  // cmplwi; ble dispatch; b default; dispatch: ...
  auto code = WithDispatch(
      {Cmplwi(6, 11, 34), Ble(6, kText + 4, kText + 12), B(kText + 8, kOutside)});
  const JumpTableBound bound = code.Bound(11);
  CHECK(bound.found);
  CHECK(bound.entries == 35);
}

TEST_CASE("An equality test after the bounds check is passed, not taken for the bound",
          "[codegen][jump_table]") {
  // The old scan took the nearest compare of the index: 4 entries.
  auto code = WithDispatch({Cmplwi(6, 11, 20), Bgt(6, kText + 4, kOutside), Cmplwi(7, 11, 3),
                            Beq(7, kText + 12, kOutside)});
  const JumpTableBound bound = code.Bound(11);
  CHECK(bound.found);
  CHECK(bound.entries == 21);
}

TEST_CASE("A compare used by an equality branch alone does not bound a jump table",
          "[codegen][jump_table]") {
  auto code = WithDispatch({Cmplwi(6, 11, 3), Beq(6, kText + 4, kOutside)});
  CHECK_FALSE(code.Bound(11).found);
}

TEST_CASE("A branch whose both sides reach the dispatch does not bound a jump table",
          "[codegen][jump_table]") {
  auto code = WithDispatch({Cmplwi(6, 11, 20), Bgt(6, kText + 4, kText + 12), kNop});
  CHECK_FALSE(code.Bound(11).found);
}

TEST_CASE("A branch over code between the bounds check and the dispatch keeps the bound",
          "[codegen][jump_table]") {
  // cmpwi r4,0; beq skip; li r5,1; skip: dispatch
  auto code = WithDispatch({Cmplwi(6, 11, 20), Bgt(6, kText + 4, kOutside), Cmpwi(7, 4, 0),
                            Beq(7, kText + 12, kText + 20), Addi(5, 0, 1)});
  CHECK(code.Bound(11).entries == 21);
  // The same, but the skipped code writes the index: no bound.
  auto written = WithDispatch({Cmplwi(6, 11, 20), Bgt(6, kText + 4, kOutside), Cmpwi(7, 4, 0),
                               Beq(7, kText + 12, kText + 20), Addi(11, 0, 1)});
  CHECK_FALSE(written.Bound(11).found);
}

TEST_CASE("A conditional return bounds a jump table", "[codegen][jump_table]") {
  auto code = WithDispatch({Cmplwi(6, 11, 20), Bgtlr(6)});
  CHECK(code.Bound(11).entries == 21);
}

TEST_CASE("A write of the index register after the bounds branch drops the bound",
          "[codegen][jump_table]") {
  // The old scan ignored the write and kept 21.
  auto code = WithDispatch({Cmplwi(6, 11, 20), Bgt(6, kText + 4, kOutside), Lwz(11, 12, 31)});
  CHECK_FALSE(code.Bound(11).found);
}

TEST_CASE("A repeat of the write that produced the compared value keeps the bound",
          "[codegen][jump_table]") {
  auto code = WithDispatch(
      {Lwz(11, 8, 31), Cmplwi(6, 11, 20), Bgt(6, kText + 8, kOutside), Lwz(11, 8, 31)});
  CHECK(code.Bound(11).entries == 21);
}

TEST_CASE("A store between the repeated loads drops the bound", "[codegen][jump_table]") {
  auto code = WithDispatch({Lwz(11, 8, 31), Cmplwi(6, 11, 20), Bgt(6, kText + 8, kOutside),
                            Stw(3, 8, 31), Lwz(11, 8, 31)});
  CHECK_FALSE(code.Bound(11).found);
}

TEST_CASE("A copy of the compared register made after the branch keeps the bound",
          "[codegen][jump_table]") {
  auto code = WithDispatch({Cmplwi(6, 3, 20), Bgt(6, kText + 4, kOutside), Mr(11, 3)});
  CHECK(code.Bound(11).entries == 21);
}

TEST_CASE("A copy made before the compare of its source keeps the bound",
          "[codegen][jump_table]") {
  auto code = WithDispatch({Mr(11, 3), Cmplwi(6, 3, 20), Bgt(6, kText + 8, kOutside)});
  CHECK(code.Bound(11).entries == 21);
}

TEST_CASE("A copy made between the compare and the branch keeps the bound",
          "[codegen][jump_table]") {
  // cmplwi cr6,r4,2; mr r30,r4; bgt default (the analysis test's w1)
  auto code = WithDispatch({Cmplwi(6, 3, 20), Mr(11, 3), Bgt(6, kText + 8, kOutside)});
  CHECK(code.Bound(11).entries == 21);
  // The source written between the compare and the copy: no bound.
  auto written = WithDispatch(
      {Cmplwi(6, 3, 20), Addi(3, 3, 1), Mr(11, 3), Bgt(6, kText + 12, kOutside)});
  CHECK_FALSE(written.Bound(11).found);
}

TEST_CASE("A compare of an unrelated register does not bound a jump table",
          "[codegen][jump_table]") {
  auto code = WithDispatch({Cmplwi(6, 3, 20), Bgt(6, kText + 4, kOutside)});
  CHECK_FALSE(code.Bound(11).found);
  // The branch's field written again by another compare before it.
  auto rewritten =
      WithDispatch({Cmplwi(6, 11, 20), Cmplwi(6, 4, 5), Bgt(6, kText + 8, kOutside)});
  CHECK_FALSE(rewritten.Bound(11).found);
}

TEST_CASE("A signed compare with an immediate of 0 or more bounds a jump table",
          "[codegen][jump_table]") {
  auto code = WithDispatch({Cmpwi(6, 11, 20), Bgt(6, kText + 4, kOutside)});
  CHECK(code.Bound(11).entries == 21);
  auto negative = WithDispatch({Cmpwi(6, 11, -1), Bgt(6, kText + 4, kOutside)});
  CHECK_FALSE(negative.Bound(11).found);
}

TEST_CASE("A call between the bounds check and the dispatch drops the bound",
          "[codegen][jump_table]") {
  auto code = WithDispatch(
      {Cmplwi(6, 11, 20), Bgt(6, kText + 4, kOutside), Bl(kText + 8, kText + 0x900)});
  CHECK_FALSE(code.Bound(11).found);
}

TEST_CASE("A mask of the index register bounds a jump table, up to the entry limit",
          "[codegen][jump_table]") {
  auto code = WithDispatch({Clrlwi(11, 3, 28)});
  const JumpTableBound bound = code.Bound(11);
  CHECK(bound.found);
  CHECK_FALSE(bound.from_compare);
  CHECK(bound.entries == 16);
  auto wide = WithDispatch({Clrlwi(11, 3, 16)});
  CHECK(wide.Bound(11, 512).entries == 512);
}

namespace {

class TextModule : public rex::runtime::Module {
 public:
  explicit TextModule(const std::vector<uint32_t>& words) : Module(nullptr) {
    for (uint32_t w : words) {
      text_.push_back(static_cast<uint8_t>(w >> 24));
      text_.push_back(static_cast<uint8_t>(w >> 16));
      text_.push_back(static_cast<uint8_t>(w >> 8));
      text_.push_back(static_cast<uint8_t>(w));
    }
    binary_sections_ = {
        {".text", kText, static_cast<uint32_t>(text_.size()), text_.data(), true, false},
    };
  }
  const std::string& name() const override { return name_; }
  bool is_executable() const override { return true; }
  uint32_t base_address() const override { return kText; }
  uint32_t image_size() const override { return 0x10000; }
  uint32_t entry_point() const override { return kText; }

 private:
  std::string name_{"jump_tables"};
  std::vector<uint8_t> text_;
};

std::optional<JumpTable> Detect(const std::vector<uint32_t>& words, uint32_t bctr) {
  TextModule module(words);
  const BinaryView binary = BinaryView::fromModule(module);
  DecodedBinary decoded(binary);
  decoded.decode();
  const CodeRegion region{kText, kText + static_cast<uint32_t>(words.size()) * 4};
  const std::unordered_set<uint32_t> known{kText};
  return detectJumpTable(decoded, bctr, region, kText, bctr + 4, &known);
}

}  // namespace

TEST_CASE("A shifted halfword jump table is read two bytes per entry", "[codegen][jump_table]") {
  // Upstream aeaeaddb: lhzx then a shift before the add was read as bytes.
  std::vector<uint32_t> words = {
      Cmplwi(6, 3, 3),                       // 00
      Bgt(6, kText + 0x04, kText + 0x54),    // 04
      Lis(12, 0x8200),                       // 08
      Slwi(11, 3, 1),                        // 0C
      Addi(12, 12, 0x30),                    // 10 table 0x82000030
      Lhzx(0, 12, 11),                       // 14
      Lis(12, 0x8200),                       // 18
      Addi(12, 12, 0),                       // 1C base 0x82000000
      Slwi(0, 0, 2),                         // 20
      Add(12, 12, 0),                        // 24
      Mtctr(12),                             // 28
      kBctr,                                 // 2C
      0x00100011, 0x00120013,                // 30 halfwords 0x10..0x13
      kNop,       kNop,                      // 38
      Addi(3, 0, 0), Addi(3, 0, 1), Addi(3, 0, 2), Addi(3, 0, 3),  // 40..4C
      kBlr,                                  // 50
      kBlr,                                  // 54 default
  };
  const auto jt = Detect(words, kText + 0x2C);
  REQUIRE(jt.has_value());
  CHECK(jt->indexRegister == 3);
  CHECK(jt->targets ==
        std::vector<uint32_t>{kText + 0x40, kText + 0x44, kText + 0x48, kText + 0x4C});
}

TEST_CASE("Only an mtspr to CTR is taken for the jump table's mtctr", "[codegen][jump_table]") {
  // Upstream 7d8175ef: the mtxer nearer the bctr was taken for the mtctr.
  const std::vector<uint32_t> words = {
      Cmplwi(6, 3, 1),                     // 00
      Bgt(6, kText + 0x04, kText + 0x30),  // 04
      Lis(12, 0x8200),                     // 08
      Slwi(0, 3, 2),                       // 0C
      Addi(12, 12, 0x24),                  // 10 table 0x82000024
      Lwzx(0, 12, 0),                      // 14
      Mtctr(0),                            // 18
      Mtxer(5),                            // 1C
      kBctr,                               // 20
      kText + 0x2C, kText + 0x30,          // 24, 28 entries
      kBlr, kBlr,                          // 2C, 30 cases (30 also the default)
      kBlr,                                // 34
  };
  const auto jt = Detect(words, kText + 0x20);
  REQUIRE(jt.has_value());
  CHECK(jt->targets == std::vector<uint32_t>{kText + 0x2C, kText + 0x30});
}

TEST_CASE("A jump table with no bounds check ends at its lowest target", "[codegen][jump_table]") {
  // The word at the first case, 0x82000010, is itself a valid target: the
  // old read took it for a fourth entry.
  std::vector<uint32_t> words = {
      Lis(12, 0x8200),                                  // 00
      Slwi(0, 3, 2),                                    // 04
      Addi(12, 12, 0x18),                               // 08 table 0x82000018
      Lwzx(0, 12, 0),                                   // 0C
      Mtctr(0),                                         // 10
      kBctr,                                            // 14
      kText + 0x24, kText + 0x28, kText + 0x2C,         // 18..20
      0x82000010,                                       // 24 lwz r16,16(r0)
      Addi(3, 0, 1),                                    // 28
      kBlr,                                             // 2C
      0,                                                // 30
  };
  const auto jt = Detect(words, kText + 0x14);
  REQUIRE(jt.has_value());
  CHECK(jt->targets == std::vector<uint32_t>{kText + 0x24, kText + 0x28, kText + 0x2C});
}
