/**
 * @file        kernel/xboxkrnl/bug_check.h
 * @brief       Guest stop diagnostics and bounded best-effort stack inspection
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace rex::memory {
class Memory;
}

namespace rex::kernel::xboxkrnl {

struct BugCheckInfo {
  uint32_t code = 0;
  std::array<uint32_t, 4> params{};
  uint32_t guest_lr = 0;
  uint32_t guest_sp = 0;
  uint32_t thread_id = 0;
};

// Runs synchronously after the stop line is flushed, before the guest break.
// The span is valid only during the call. Keep the hook's code alive until all
// callers have stopped; replacing the hook does not wait for in-flight calls.
using BugCheckHook = void (*)(const BugCheckInfo&, std::span<const uint32_t>) noexcept;
BugCheckHook SetBugCheckHook(BugCheckHook hook);

// Emits diagnostics and invokes the optional hook, without breaking. The
// kernel entry point calls this first, then retains its original stop behavior.
void ReportBugCheck(const BugCheckInfo& info, const memory::Memory* memory = nullptr);

namespace detail {

// Fault-safe OS copy, never a query followed by an unguarded dereference.
// Failure leaves value unchanged. May fail if the OS denies self inspection.
bool TryReadBugCheckWord(const memory::Memory* memory, uint32_t address, uint32_t& value);

struct BugCheckStack {
  std::array<uint32_t, 16> return_addresses{};
  size_t count = 0;
};

// PPC backchain: the first word is the caller's SP; its saved LR is at next-8.
// This is diagnostic evidence only: a structurally plausible stack can be stale.
template <typename Read32>
BugCheckStack WalkBugCheckStack(uint32_t sp, Read32&& read32) {
  BugCheckStack stack;
  const uint32_t base = sp;
  while (stack.count < stack.return_addresses.size()) {
    if (sp < 0x70000000u || sp >= 0x7F000000u || (sp & 7) || sp - base > 0x100000u) {
      break;
    }
    uint32_t next = 0, lr = 0;
    if (!read32(sp, next) || next <= sp || next > 0x7F000000u || next - sp > 0x10000u ||
        (next & 7) || !read32(next - 8, lr) || lr < 0x80000000u || lr >= 0xA0000000u || (lr & 3)) {
      break;
    }
    stack.return_addresses[stack.count++] = lr;
    sp = next;
  }
  return stack;
}

}  // namespace detail
}  // namespace rex::kernel::xboxkrnl
