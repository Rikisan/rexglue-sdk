/**
 * @file        kernel/mutant_and_wait_test.cpp
 * @brief       NtReleaseMutant's previous count, and the waits for all that
 *              NtWaitForMultipleObjectsEx refuses
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include <rex/kernel/xboxkrnl/wait_rules.h>
#include <rex/system/mutant_ownership.h>
#include <rex/system/xtypes.h>

using rex::X_STATUS;  // The X_STATUS_ macros name it unqualified.
using rex::kernel::xboxkrnl::kMaximumWaitObjects;
using rex::kernel::xboxkrnl::WaitAllNamesAnObjectTwice;
using rex::system::MutantOwnership;

namespace {
// Two threads, as the mutant sees them: only their addresses (writable, so
// the linker can't fold them into one).
int thread_a_object = 1, thread_b_object = 2;
const void* const a = &thread_a_object;
const void* const b = &thread_b_object;
}  // namespace

TEST_CASE("A mutant's previous count is its signal state before the release", "[kernel][mutants]") {
  MutantOwnership mutant;
  mutant.Acquire(a);
  mutant.Acquire(a);
  mutant.Acquire(a);
  CHECK(mutant.depth() == 3);
  // Held three times: -2, then -1, then 0, and the mutant is free.
  CHECK(mutant.Release(a) == -2);
  CHECK(mutant.Release(a) == -1);
  CHECK(mutant.owner() == a);
  CHECK(mutant.Release(a) == 0);
  CHECK(mutant.owner() == nullptr);
  CHECK(mutant.depth() == 0);
}

TEST_CASE("A release by a thread that doesn't own the mutant changes nothing",
          "[kernel][mutants]") {
  MutantOwnership mutant;
  CHECK(mutant.Release(a) == 0);  // Free.
  mutant.Acquire(a);
  CHECK(mutant.Release(b) == 0);
  CHECK(mutant.owner() == a);
  CHECK(mutant.depth() == 1);
  CHECK(mutant.Release(nullptr) == 0);
  CHECK(mutant.depth() == 1);
  // The owner releases; then b acquires it afresh.
  CHECK(mutant.Release(a) == 0);
  mutant.Acquire(b);
  CHECK(mutant.owner() == b);
  CHECK(mutant.depth() == 1);
  CHECK(mutant.Release(b) == 0);
}

TEST_CASE("A wait for all can't name an object twice", "[kernel][wait]") {
  int x = 0, y = 0, z = 0;
  const std::vector<const int*> distinct = {&x, &y, &z};
  const std::vector<const int*> repeated = {&x, &y, &x};
  constexpr uint32_t kWaitAll = 0, kWaitAny = 1;
  CHECK_FALSE(WaitAllNamesAnObjectTwice(kWaitAll, std::span<const int* const>(distinct)));
  CHECK(WaitAllNamesAnObjectTwice(kWaitAll, std::span<const int* const>(repeated)));
  // A wait for any may repeat one.
  CHECK_FALSE(WaitAllNamesAnObjectTwice(kWaitAny, std::span<const int* const>(repeated)));
  // Empty and single.
  CHECK_FALSE(WaitAllNamesAnObjectTwice(kWaitAll, std::span<const int* const>()));
  CHECK_FALSE(WaitAllNamesAnObjectTwice(kWaitAll, std::span<const int* const>(distinct).first(1)));
}

TEST_CASE("A wait for all compares the objects, not their references", "[kernel][wait]") {
  // Two handles to one object give two references to it.
  auto object = std::make_shared<int>(0);
  auto other = std::make_shared<int>(0);
  const std::vector<std::shared_ptr<int>> by_two_handles = {object, other, object};
  CHECK(WaitAllNamesAnObjectTwice(0, std::span<const std::shared_ptr<int>>(by_two_handles)));
}

TEST_CASE("Multi-object wait limits and status", "[kernel][wait]") {
  CHECK(kMaximumWaitObjects == 64);
  CHECK(X_STATUS_INVALID_PARAMETER_MIX == X_STATUS(0xC0000030));
}
