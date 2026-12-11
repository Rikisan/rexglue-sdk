/**
 * @file        codegen/jump_table_bounds.cpp
 * @brief       The entry count of a jump table from the code before its bctr
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * The bounding-branch rules follow upstream rexglue 5f7e1d4b (Tom Clay and
 * thorgny, "take a jump table bound from the branch before the dispatch"),
 * written for this tree: register effects come from the caller-register
 * table, copies (mr) of the index are followed, a signed compare with an
 * immediate of 0 or more bounds too, and side exits before the bounding
 * branch are passed.
 */

#include "jump_table_bounds.h"

#include <algorithm>
#include <array>
#include <string_view>

#include "codegen_logging.h"
#include "decoded_binary.h"
#include "gpr_access.h"

namespace rex::codegen {

namespace {

using ppc::Instruction;
using ppc::Opcode;

constexpr uint32_t kBranchOptionMask = 0x1C;
constexpr uint32_t kBranchIfTrue = 0x0C;
constexpr uint32_t kBranchIfFalse = 0x04;
constexpr uint32_t kBitLT = 0;
constexpr uint32_t kBitGT = 1;
constexpr uint8_t kEveryCRField = 0xFF;

constexpr uint32_t Bit(uint32_t reg) {
  return uint32_t{1} << reg;
}

uint32_t Word(const Instruction& insn) {
  return static_cast<uint32_t>(insn.code);
}

// The CR fields an instruction writes, bit n for crn. A call and a word the
// disassembler does not know give every field.
uint8_t CRFieldsWritten(const Instruction& insn) {
  if (isCall(insn))
    return kEveryCRField;
  const GprAccess access = GprAccessOf(Word(insn), insn.address);
  if (!access.decoded)
    return kEveryCRField;
  const std::string_view name = access.mnemonic;
  const uint32_t word = Word(insn);
  const uint32_t primary = word >> 26;
  if (name.starts_with("mtcr") || name.starts_with("mtocrf"))
    return kEveryCRField;
  if (name.starts_with("cmp") || name.starts_with("fcmp") || name.starts_with("mcr") ||
      name.starts_with("cr")) {
    return static_cast<uint8_t>(1u << ((word >> 23) & 7));
  }
  if (name.ends_with('.')) {
    if (primary == 4 || primary == 5 || primary == 6)
      return 1u << 6;
    if (primary == 59 || primary == 63)
      return 1u << 1;
    return 1u << 0;
  }
  return 0;
}

// Whether an instruction may change the low 32 bits of a register. A move of a
// register to itself (mr / or rN,rN,rN, ori rN,rN,0 such as the nop) and a
// rotate by 0 with the full mask do not. A word the disassembler does not know
// may.
bool WritesGpr(const Instruction& insn, uint8_t reg) {
  const GprAccess access = GprAccessOf(Word(insn), insn.address);
  if (!access.decoded)
    return true;
  if (!(access.may_write & Bit(reg)))
    return false;
  if (insn.opcode == Opcode::rlwinm)
    return !(insn.M.RS == reg && insn.M.RA == reg && insn.M.SH == 0 && insn.M.MB == 0 &&
             insn.M.ME == 31);
  if (insn.opcode == Opcode::mr || insn.opcode == Opcode::or_)
    return !(insn.X.RT == reg && insn.X.RA == reg && insn.X.RB == reg);
  if (insn.opcode == Opcode::ori)
    return !(insn.D.RT == reg && insn.D.RA == reg && insn.D.UIMM() == 0);
  return true;
}

bool WritesMemory(const Instruction& insn) {
  const GprAccess access = GprAccessOf(Word(insn), insn.address);
  const std::string_view name = access.mnemonic;
  return !access.decoded || name.starts_with("st") || name.starts_with("dcbz");
}

// mr dst, src (or dst,src,src) with dst != src: the source register.
bool IsCopy(const Instruction& insn, uint8_t& dst, uint8_t& src) {
  if ((insn.opcode != Opcode::mr && insn.opcode != Opcode::or_) || insn.X.RT != insn.X.RB ||
      insn.X.RA == insn.X.RT)
    return false;
  dst = static_cast<uint8_t>(insn.X.RA);
  src = static_cast<uint8_t>(insn.X.RT);
  return true;
}

// An instruction that writes exactly `reg`, from registers other than `reg`
// and memory only: running it again gives the same value while those do not
// change.
bool IsRepeatable(const Instruction& insn, uint8_t reg) {
  const GprAccess access = GprAccessOf(Word(insn), insn.address);
  if (!access.decoded || access.writes != Bit(reg) || access.may_write != Bit(reg) ||
      (access.reads & Bit(reg)))
    return false;
  constexpr std::array<std::string_view, 7> kPrefixes = {"mf",    "adde",   "addme", "addze",
                                                         "subfe", "subfme", "subfze"};
  const std::string_view name = access.mnemonic;
  return std::none_of(kPrefixes.begin(), kPrefixes.end(),
                      [&](std::string_view prefix) { return name.starts_with(prefix); });
}

bool IsPlainCRTest(const Instruction& branch) {
  if (branch.opcode != Opcode::bc && branch.opcode != Opcode::bclr)
    return false;
  const uint32_t options =
      (branch.opcode == Opcode::bclr ? branch.XL.BO : branch.B.BO) & kBranchOptionMask;
  return options == kBranchIfTrue || options == kBranchIfFalse;
}

class BoundScan {
 public:
  BoundScan(const InsnFetch& fetch, uint32_t bctr, uint32_t lowest, uint8_t index_reg,
            uint32_t scan_limit, uint32_t max_entries)
      : fetch_(fetch),
        bctr_(bctr),
        lowest_(lowest),
        index_(index_reg),
        limit_(scan_limit),
        max_entries_(max_entries) {}

  JumpTableBound Run() {
    uint32_t addr = bctr_;
    while (scanned_ < limit_ && addr >= lowest_ + 4) {
      addr -= 4;
      ++scanned_;
      const Instruction* insn = fetch_(addr);
      if (!insn)
        return NoBound("no instruction", addr);

      const Instruction* branch = nullptr;
      bool table_on_taken_side = false;
      if (isTerminator(*insn) && isConditional(*insn)) {
        branch = insn;
      } else if (isTerminator(*insn)) {
        // cmplwi idx,N; ble dispatch; b default; dispatch: ...
        const Instruction* before = addr >= lowest_ + 4 ? fetch_(addr - 4) : nullptr;
        const bool inverted = insn->opcode == Opcode::b && LeavesSpan(*insn) && before &&
                              before->opcode == Opcode::bc && isConditional(*before) &&
                              before->branch_target == addr + 4;
        if (!inverted || repeat_)
          return NoBound("unconditional terminator", addr);
        branch = before;
        table_on_taken_side = true;
        addr -= 4;
        ++scanned_;
      }

      if (branch) {
        JumpTableBound bound = TryBranch(*branch, table_on_taken_side);
        if (bound.found)
          return bound;
        // Not the bound: pass a plain CR test and look further back. Its other
        // side leaves the span or lands inside it, where every instruction is
        // checked for writes to the index as if it ran. With a repeated write
        // the bounding branch must be the nearest one.
        if (repeat_ || !IsPlainCRTest(*branch))
          return NoBound("branch that does not bound and cannot be passed", branch->address);
        REXCODEGEN_TRACE("jumpTableBound: bctr=0x{:08X} passing branch at 0x{:08X}", bctr_,
                         branch->address);
        continue;
      }

      if (repeat_) {
        if (!KeepsRepeatedValue(*insn))
          return NoBound("index register written", repeat_->address);
        repeat_fields_ |= CRFieldsWritten(*insn);
        continue;
      }

      if (!WritesGpr(*insn, index_))
        continue;

      if (insn->opcode == Opcode::rlwinm && insn->M.RA == index_ && insn->M.SH == 0 &&
          insn->M.ME == 31 && insn->M.MB > 0) {
        JumpTableBound bound;
        bound.entries = std::min(1u << (32 - insn->M.MB), max_entries_);
        bound.found = true;
        REXCODEGEN_TRACE("jumpTableBound: bctr=0x{:08X} bound {} from clrlwi at 0x{:08X}", bctr_,
                         bound.entries, addr);
        return bound;
      }

      uint8_t dst, src;
      if (IsCopy(*insn, dst, src) && dst == index_) {
        REXCODEGEN_TRACE("jumpTableBound: bctr=0x{:08X} index r{} is a copy of r{} (0x{:08X})",
                         bctr_, index_, src, addr);
        index_ = src;
        continue;
      }

      if (!IsRepeatable(*insn, index_))
        return NoBound("index register written", addr);
      repeat_ = insn;
      repeat_sources_ = GprAccessOf(Word(*insn), insn->address).reads;
    }
    return NoBound("scan limit or function start", addr);
  }

 private:
  JumpTableBound NoBound(std::string_view reason, uint32_t at) const {
    REXCODEGEN_TRACE("jumpTableBound: bctr=0x{:08X} no bound, {} at 0x{:08X}", bctr_, reason, at);
    return {};
  }

  bool LeavesSpan(const Instruction& branch) const {
    return branch.branch_target &&
           (*branch.branch_target <= branch.address || *branch.branch_target > bctr_);
  }

  bool KeepsRepeatedValue(const Instruction& insn) const {
    return !isCall(insn) && !WritesMemory(insn) && !WritesGpr(insn, index_) &&
           !(GprAccessOf(Word(insn), insn.address).may_write & repeat_sources_);
  }

  // Between a copy and the compare that reads its other side, neither
  // register written: index and compared register hold the same value there.
  bool FindCopy(uint32_t compare_addr, uint32_t scanned, uint8_t index, uint8_t compared) const {
    uint32_t addr = compare_addr;
    while (scanned < limit_ && addr >= lowest_ + 4) {
      addr -= 4;
      ++scanned;
      const Instruction* insn = fetch_(addr);
      if (!insn || (isTerminator(*insn) && !isConditional(*insn)) || isCall(*insn))
        return false;
      uint8_t dst, src;
      if (IsCopy(*insn, dst, src) &&
          ((dst == index && src == compared) || (dst == compared && src == index)))
        return true;
      if (WritesGpr(*insn, index) || WritesGpr(*insn, compared))
        return false;
    }
    return false;
  }

  JumpTableBound TryBranch(const Instruction& branch, bool table_on_taken_side) const {
    const uint32_t branch_addr = branch.address;
    const bool is_return = branch.opcode == Opcode::bclr;
    if (branch.opcode != Opcode::bc && !is_return)
      return NoBound("branch is not bc or bclr", branch_addr);
    const uint32_t options = (is_return ? branch.XL.BO : branch.B.BO) & kBranchOptionMask;
    const uint32_t condition_bit = is_return ? branch.XL.BI : branch.B.BI;
    if (options != kBranchIfTrue && options != kBranchIfFalse)
      return NoBound("branch does not test one CR bit", branch_addr);
    if (!table_on_taken_side && !is_return && !LeavesSpan(branch))
      return NoBound("both sides of the branch reach the bctr", branch_addr);

    const uint32_t field = condition_bit >> 2;
    const uint32_t bit = condition_bit & 3;
    const bool branches_when_set = options == kBranchIfTrue;
    const bool set_on_table_side = branches_when_set == table_on_taken_side;
    const bool is_inclusive = bit == kBitGT && !set_on_table_side;
    const bool is_exclusive = bit == kBitLT && set_on_table_side;
    if (!is_inclusive && !is_exclusive)
      return NoBound("branch condition is not an upper limit", branch_addr);
    if (repeat_ && (repeat_fields_ & (1u << field)))
      return NoBound("CR field written after the repeated write", branch_addr);

    const Instruction* compare = nullptr;
    uint32_t limit_value = 0;
    bool found_first_write = repeat_ == nullptr;
    // The register holding the index, going back from the branch.
    uint8_t index = index_;
    uint32_t scanned = scanned_;
    uint32_t addr = branch_addr;
    while (scanned < limit_ && addr >= lowest_ + 4) {
      addr -= 4;
      ++scanned;
      const Instruction* insn = fetch_(addr);
      if (!insn)
        return NoBound("no instruction", addr);
      if (isTerminator(*insn) && !isConditional(*insn))
        return NoBound("unconditional terminator before the branch", addr);

      const bool is_conditional_branch = isTerminator(*insn) && !isCall(*insn);
      const bool writes_field = (CRFieldsWritten(*insn) & (1u << field)) != 0;
      if (compare) {
        // Looking for the write the repeat repeats.
        if (Word(*insn) == Word(*repeat_)) {
          found_first_write = true;
          break;
        }
        if (is_conditional_branch || (KeepsRepeatedValue(*insn) && !writes_field))
          continue;
        break;
      }

      // A copy into the index between the compare and the branch
      // (cmplwi r4,N; mr r30,r4; bgt): before it the index is in its source.
      uint8_t dst, src;
      if (!repeat_ && IsCopy(*insn, dst, src) && dst == index) {
        index = src;
        continue;
      }
      if (WritesGpr(*insn, index))
        return NoBound("index register written before the branch", addr);
      if (!writes_field) {
        if (repeat_ && !is_conditional_branch && !KeepsRepeatedValue(*insn))
          break;
        continue;
      }

      const bool is_unsigned = insn->opcode == Opcode::cmpli;
      if ((!is_unsigned && insn->opcode != Opcode::cmpi) || ((Word(*insn) >> 23) & 7) != field)
        return NoBound("CR field not written by a compare with an immediate", addr);
      if (!is_unsigned && insn->D.SIMM() < 0)
        return NoBound("signed compare with a negative immediate", addr);
      limit_value = is_unsigned ? insn->D.UIMM() : static_cast<uint32_t>(insn->D.SIMM());
      if (is_exclusive && limit_value == 0)
        return NoBound("limit of 0", addr);
      const uint8_t compared = static_cast<uint8_t>(insn->D.RA);
      if (compared != index) {
        if (repeat_ || !FindCopy(addr, scanned, index, compared))
          return NoBound("compare of another register", addr);
        REXCODEGEN_TRACE("jumpTableBound: bctr=0x{:08X} compare of r{}, a copy of index r{}",
                         bctr_, compared, index);
      }
      compare = insn;
      if (!repeat_)
        break;
    }

    if (!found_first_write)
      return NoBound("repeated write not matched", repeat_->address);
    if (!compare)
      return NoBound("no compare down to", addr);

    JumpTableBound bound;
    bound.entries = is_inclusive ? limit_value + 1 : limit_value;
    bound.found = true;
    bound.from_compare = true;
    REXCODEGEN_TRACE("jumpTableBound: bctr=0x{:08X} bound {} from compare at 0x{:08X}, branch at "
                     "0x{:08X}",
                     bctr_, bound.entries, compare->address, branch_addr);
    return bound;
  }

  const InsnFetch& fetch_;
  const uint32_t bctr_;
  const uint32_t lowest_;
  uint8_t index_;
  const uint32_t limit_;
  const uint32_t max_entries_;
  uint32_t scanned_ = 0;
  const Instruction* repeat_ = nullptr;
  uint32_t repeat_sources_ = 0;
  uint8_t repeat_fields_ = 0;
};

}  // namespace

JumpTableBound FindJumpTableBound(const InsnFetch& fetch, uint32_t bctr, uint32_t lowest,
                                  uint8_t index_reg, uint32_t scan_limit, uint32_t max_entries) {
  if (index_reg >= 32)
    return {};
  return BoundScan(fetch, bctr, lowest, index_reg, scan_limit, max_entries).Run();
}

}  // namespace rex::codegen
