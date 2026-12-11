/**
 * @file        system/memory_watch_stats.h
 * @brief       Diagnostic counters of physical memory watches
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rex::memory {

enum class MemoryWatchSource : uint8_t {
  kOther,
  kUploadHash,
  kSharedMemory,
  kPrimitiveCache,
  kCount
};
enum class MemoryWatchOperation : uint8_t { kWriteProtect, kReadProtect, kRestore };

struct MemoryWatchCounters {
  uint64_t requests = 0, requested_pages = 0, already_armed_pages = 0;
  uint64_t armed_pages = 0, rearmed_pages = 0;
  uint64_t write_calls = 0, write_pages = 0, read_calls = 0, read_pages = 0;
  // failures is emitted as an absolute window count so a single failure cannot round to zero.
  uint64_t restore_calls = 0, restore_pages = 0, protect_ticks = 0, failures = 0;
  uint64_t invalidations = 0, exact_invalidations = 0, skipped_invalidations = 0;
  uint64_t trigger_pages = 0, unwatched_pages = 0, valid_pages = 0, gpu_pages = 0;
};

struct MemoryWatchSnapshot {
  bool enabled = false;
  uint32_t page_size = 0;
  MemoryWatchCounters shared;
  std::array<MemoryWatchCounters, 3> aliases{};
  std::array<MemoryWatchCounters, size_t(MemoryWatchSource::kCount)> sources{};
};

// Memory owns this recorder. All mutations require the global critical region.
// No per-page storage, clocks or counter updates while disabled. Frames are
// command-processor swap intervals, not a synchronized frame for every guest thread.
class MemoryWatchDiagnostics {
 public:
  bool enabled() const { return counts_.enabled; }
  void Reset(bool enabled, uint32_t page_size);
  void AdvanceFrame();
  MemoryWatchSnapshot Take();
  void Request(size_t alias, MemoryWatchSource source, uint32_t pages);
  void AlreadyArmed(size_t alias, MemoryWatchSource source, uint32_t pages = 1);
  void Arm(size_t alias, MemoryWatchSource source, uint32_t page, uint32_t page_count);
  void Protect(size_t alias, MemoryWatchSource source, MemoryWatchOperation operation,
               uint32_t pages, uint64_t ticks, bool success);
  void SharedInvalidation(uint32_t requested, uint32_t expanded, uint32_t valid, uint32_t gpu,
                          bool exact);
  void Invalidate(size_t alias, uint32_t trigger_pages, uint32_t unwatched_pages, bool exact,
                  bool skipped);

 private:
  MemoryWatchSnapshot counts_;
  uint32_t frame_ = 1;
  std::array<std::vector<uint32_t>, 3> last_armed_frame_;
};

std::vector<std::string> FormatMemoryWatchStats(const MemoryWatchSnapshot& stats, size_t frames,
                                                uint64_t tick_frequency);

}  // namespace rex::memory
