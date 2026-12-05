/**
 * @brief Deferred readback completion, independent of the graphics API.
 * @license BSD 3-Clause License; see LICENSE in the project root.
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace rex::graphics::native {

// Copy has submission and host_visible fields. Await covers all earlier
// submissions; invalidate makes the listed mappings visible to the CPU.
// The caller resets host_visible whenever it records another write.
// Command processor thread only; nullptr entries preserve failed lookups.
template <typename Copy, typename Await, typename Invalidate>
bool CompleteDeferredCopies(const std::vector<Copy*>& copies, std::vector<Copy*>& pending,
                            Await&& await, Invalidate&& invalidate) {
  pending.clear();
  uint64_t latest = 0;
  for (Copy* copy : copies) {
    if (copy && copy->submission) {
      latest = std::max(latest, copy->submission);
      if (!copy->host_visible && std::find(pending.begin(), pending.end(), copy) == pending.end()) {
        pending.push_back(copy);
      }
    }
  }
  if (!latest || !await(latest)) {
    return false;
  }
  if (!pending.empty() && !invalidate(pending)) {
    return false;
  }
  // Commit visibility only after both operations succeeded. A later request
  // must retry an invalidation that failed, even though its fence completed.
  for (Copy* copy : pending) {
    copy->host_visible = true;
  }
  return true;
}

}  // namespace rex::graphics::native
