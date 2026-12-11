/**
 * @file        codegen/jump_table_bounds.h
 * @brief       The entry count of a jump table from the code before its bctr
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <functional>

#include "ppc/instruction.h"

namespace rex::codegen {

struct JumpTableBound {
  uint32_t entries = 0;
  bool found = false;
  // From an upper-limit branch on a compare. A clrlwi mask gives a bound that
  // is not from a compare: such a table, and one without a bound, is read only
  // as far as its entries look like entries.
  bool from_compare = false;
};

// The decoded instruction at an address, or null where there is none.
using InsnFetch = std::function<const ppc::Instruction*(uint32_t address)>;

/**
 * Scans back from a bctr for the bound of its index register. The scan goes no
 * lower than `lowest` and no further than `scan_limit` instructions.
 *
 * Down to the nearest conditional branch, the index register may be:
 * - masked by clrlwi (rlwinm with SH 0, ME 31 and MB above 0): 2^(32-MB)
 *   entries, at most `max_entries`; the scan ends there;
 * - a copy (mr) of another register, which is followed instead;
 * - written once by an instruction that repeats the write that produced the
 *   compared value (a reload after the bounds check, see below).
 * Any other write, an unconditional terminator or a call gives no bound.
 *
 * A branch bounds the table when all of these hold:
 * - it is a bc or bclr that tests one CR bit, LT or GT, without CTR;
 * - its other side leaves the code from the branch to the bctr (a target
 *   outside that span, a conditional return, or a branch over a `b` out of
 *   the span whose taken side reaches the bctr);
 * - the nearest earlier write to its CR field is a cmpli or cmpi (immediate
 *   0 or more) of the index register, or of a register the index is a copy
 *   of (an mr before the compare with neither written in between, or between
 *   the compare and the branch with the source not written), and nothing
 *   between the compare and the bctr writes the index register (except the
 *   repeat).
 * GT clear on the table's side gives the immediate plus one entries, LT set
 * the immediate (no bound for 0). An EQ or SO test does not bound.
 *
 * A branch that does not bound the table but tests one CR bit (bc or bclr,
 * without CTR or link) is passed and the scan goes on before it: its other
 * side leaves the span or lands inside it, and every instruction of the span
 * is checked for writes to the index as if it ran, so a bound found further
 * back still holds at the bctr. Not after a repeated write: then the nearest
 * branch, and not the inverted form, must bound the table. Like any scan of
 * the code before a bctr, this takes the span to be entered only from its
 * start.
 *
 * The repeat: one write to the index register after the bounding branch keeps
 * the bound when the nearest write to the register before the compare has the
 * same instruction word, the instruction writes only that register and reads
 * neither it, a special register nor the carry, and no instruction between the
 * two writes (other than the compare and conditional branches) writes a
 * register it reads, the CR field of the compare or memory, or is a call.
 */
JumpTableBound FindJumpTableBound(const InsnFetch& fetch, uint32_t bctr, uint32_t lowest,
                                  uint8_t index_reg, uint32_t scan_limit, uint32_t max_entries);

}  // namespace rex::codegen
