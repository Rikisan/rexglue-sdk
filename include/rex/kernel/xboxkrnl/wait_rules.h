/**
 * @file        rex/kernel/xboxkrnl/wait_rules.h
 * @brief       What NtWaitForMultipleObjectsEx refuses before waiting
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace rex::kernel::xboxkrnl {

// MAXIMUM_WAIT_OBJECTS: a wait for more is an invalid parameter.
inline constexpr uint32_t kMaximumWaitObjects = 64;

// KWAIT_TYPE.
inline constexpr uint32_t kWaitAll = 0;

// Whether a wait for all (wait_type 0) names one object twice, by the same
// handle or by two: the kernel refuses it with STATUS_INVALID_PARAMETER_MIX
// (upstream 65142223). A wait for any may repeat objects. `objects` holds
// pointers or object references (with get()).
template <typename Ref>
bool WaitAllNamesAnObjectTwice(uint32_t wait_type, std::span<const Ref> objects) {
  if (wait_type != kWaitAll) {
    return false;
  }
  auto address = [](const Ref& ref) -> const void* {
    if constexpr (std::is_pointer_v<Ref>) {
      return ref;
    } else {
      return ref.get();
    }
  };
  // At most 64 objects, usually 2 to 4.
  for (size_t i = 0; i < objects.size(); ++i) {
    for (size_t j = i + 1; j < objects.size(); ++j) {
      if (address(objects[i]) == address(objects[j])) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace rex::kernel::xboxkrnl
