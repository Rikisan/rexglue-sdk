/**
 * @file        rex/system/mutant_ownership.h
 * @brief       Who owns a guest mutant and how many times, beside its host
 *              mutex
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <atomic>
#include <cstdint>

namespace rex::system {

// A guest mutant is a host mutex, which doesn't say how many times its owner
// holds it. NtReleaseMutant returns the mutant's previous count, its signal
// state before the release: 1 free, 0 held once, -1 held twice, and so on.
//
// Acquire runs on the thread that has just acquired the host mutex, Release
// on the releasing thread before it releases the host mutex: the mutex orders
// the owner's changes. Another thread's Release only reads the owner.
class MutantOwnership {
 public:
  void Acquire(const void* thread) {
    if (owner_.load(std::memory_order_relaxed) == thread) {
      ++depth_;
    } else {
      owner_.store(thread, std::memory_order_relaxed);
      depth_ = 1;
    }
  }

  // The previous count of a release by `thread`: its signal state before the
  // release. A thread that doesn't own the mutant (as far as is known) gets 0
  // and changes nothing; the host refuses that release anyway.
  int32_t Release(const void* thread) {
    if (!thread || owner_.load(std::memory_order_relaxed) != thread || depth_ <= 0) {
      return 0;
    }
    int32_t previous_count = 1 - depth_;
    if (--depth_ == 0) {
      owner_.store(nullptr, std::memory_order_relaxed);
    }
    return previous_count;
  }

  const void* owner() const { return owner_.load(std::memory_order_relaxed); }
  int32_t depth() const { return depth_; }

 private:
  std::atomic<const void*> owner_ = nullptr;
  int32_t depth_ = 0;
};

}  // namespace rex::system
