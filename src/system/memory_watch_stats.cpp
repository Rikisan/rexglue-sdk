/**
 * @file        system/memory_watch_stats.cpp
 * @brief       Diagnostic counters of physical memory watches
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/system/memory_watch_stats.h>
#include <rex/system/xmemory.h>

#include <algorithm>
#include <fmt/format.h>

namespace rex::memory {

void Memory::SetMemoryWatchStatsEnabled(bool enabled) {
  auto lock = global_critical_region_.Acquire();
  watch_diagnostics_.Reset(enabled, system_page_size_);
}

void Memory::AdvanceMemoryWatchStatsFrame() {
  auto lock = global_critical_region_.Acquire();
  watch_diagnostics_.AdvanceFrame();
}

MemoryWatchSnapshot Memory::TakeMemoryWatchStats() {
  auto lock = global_critical_region_.Acquire();
  return watch_diagnostics_.Take();
}

void Memory::RecordSharedMemoryInvalidation(uint32_t requested, uint32_t expanded, uint32_t valid,
                                            uint32_t gpu, bool exact) {
  auto lock = global_critical_region_.Acquire();
  watch_diagnostics_.SharedInvalidation(requested, expanded, valid, gpu, exact);
}

void MemoryWatchDiagnostics::SharedInvalidation(uint32_t requested, uint32_t expanded,
                                                uint32_t valid, uint32_t gpu, bool exact) {
  if (!enabled()) {
    return;
  }
  auto& row = counts_.shared;
  ++row.invalidations;
  row.exact_invalidations += exact;
  row.trigger_pages += requested;
  row.unwatched_pages += expanded;
  row.valid_pages += valid;
  row.gpu_pages += gpu;
}

void MemoryWatchDiagnostics::Reset(bool enabled, uint32_t page_size) {
  counts_ = {};
  counts_.enabled = enabled;
  counts_.page_size = page_size;
  frame_ = 1;
  last_armed_frame_ = {};
}

void MemoryWatchDiagnostics::AdvanceFrame() {
  if (enabled() && ++frame_ == 0) {
    frame_ = 1;
    for (auto& pages : last_armed_frame_) {
      std::fill(pages.begin(), pages.end(), 0);
    }
  }
}

MemoryWatchSnapshot MemoryWatchDiagnostics::Take() {
  auto result = counts_;
  counts_.shared = {};
  counts_.aliases = {};
  counts_.sources = {};
  return result;
}

void MemoryWatchDiagnostics::Request(size_t alias, MemoryWatchSource source, uint32_t pages) {
  if (!enabled()) {
    return;
  }
  for (auto* row : {&counts_.aliases[alias], &counts_.sources[size_t(source)]}) {
    ++row->requests;
    row->requested_pages += pages;
  }
}

void MemoryWatchDiagnostics::AlreadyArmed(size_t alias, MemoryWatchSource source,
                                          uint32_t pages) {
  if (!enabled()) {
    return;
  }
  counts_.aliases[alias].already_armed_pages += pages;
  counts_.sources[size_t(source)].already_armed_pages += pages;
}

void MemoryWatchDiagnostics::Arm(size_t alias, MemoryWatchSource source, uint32_t page,
                                 uint32_t page_count) {
  if (!enabled()) {
    return;
  }
  auto& previous = last_armed_frame_[alias];
  if (previous.empty()) {
    previous.resize(page_count);
  }
  const bool repeated = previous[page] == frame_;
  previous[page] = frame_;
  for (auto* row : {&counts_.aliases[alias], &counts_.sources[size_t(source)]}) {
    ++row->armed_pages;
    row->rearmed_pages += repeated;
  }
}

void MemoryWatchDiagnostics::Protect(size_t alias, MemoryWatchSource source,
                                     MemoryWatchOperation operation, uint32_t pages, uint64_t ticks,
                                     bool success) {
  if (!enabled()) {
    return;
  }
  for (auto* row : {&counts_.aliases[alias], &counts_.sources[size_t(source)]}) {
    row->protect_ticks += ticks;
    row->failures += !success;
    switch (operation) {
      case MemoryWatchOperation::kWriteProtect:
        ++row->write_calls;
        row->write_pages += pages;
        break;
      case MemoryWatchOperation::kReadProtect:
        ++row->read_calls;
        row->read_pages += pages;
        break;
      case MemoryWatchOperation::kRestore:
        ++row->restore_calls;
        row->restore_pages += pages;
        break;
    }
  }
}

void MemoryWatchDiagnostics::Invalidate(size_t alias, uint32_t trigger_pages,
                                        uint32_t unwatched_pages, bool exact, bool skipped) {
  if (!enabled()) {
    return;
  }
  auto& row = counts_.aliases[alias];
  row.invalidations += !skipped;
  row.exact_invalidations += !skipped && exact;
  row.skipped_invalidations += skipped;
  row.trigger_pages += skipped ? 0 : trigger_pages;
  row.unwatched_pages += skipped ? 0 : unwatched_pages;
}

std::vector<std::string> FormatMemoryWatchStats(const MemoryWatchSnapshot& stats, size_t frames,
                                                uint64_t tick_frequency) {
  if (!stats.enabled || !frames || !tick_frequency) {
    return {};
  }
  std::vector<std::string> lines;
  lines.push_back(fmt::format("config; page bytes {}, frames {}", stats.page_size, frames));
  auto append = [&](const char* group, const char* name, const MemoryWatchCounters& row) {
    auto per_frame = [&](uint64_t value) { return double(value) / double(frames); };
    lines.push_back(fmt::format(
        "{} {}; requests {:.2f}, requested pages {:.2f}, already armed {:.2f}, armed {:.2f}, "
        "rearmed {:.2f}, write calls {:.2f}, write pages {:.2f}, read calls {:.2f}, read pages "
        "{:.2f}, "
        "restore calls {:.2f}, restore pages {:.2f}, protect ms {:.4f}, failures {}, "
        "invalidations {:.2f}, exact {:.2f}, skipped {:.2f}, trigger pages {:.2f}, unwatched pages "
        "{:.2f}, "
        "valid pages {:.2f}, gpu pages {:.2f}",
        group, name, per_frame(row.requests), per_frame(row.requested_pages),
        per_frame(row.already_armed_pages), per_frame(row.armed_pages),
        per_frame(row.rearmed_pages), per_frame(row.write_calls), per_frame(row.write_pages),
        per_frame(row.read_calls), per_frame(row.read_pages), per_frame(row.restore_calls),
        per_frame(row.restore_pages),
        per_frame(row.protect_ticks) * 1000.0 / double(tick_frequency), row.failures,
        per_frame(row.invalidations), per_frame(row.exact_invalidations),
        per_frame(row.skipped_invalidations), per_frame(row.trigger_pages),
        per_frame(row.unwatched_pages), per_frame(row.valid_pages), per_frame(row.gpu_pages)));
  };
  const char* aliases[] = {"A", "C", "E"};
  const char* sources[] = {"other", "hash", "shared", "primitive"};
  for (size_t i = 0; i < stats.aliases.size(); ++i) {
    append("alias", aliases[i], stats.aliases[i]);
  }
  for (size_t i = 0; i < stats.sources.size(); ++i) {
    append("source", sources[i], stats.sources[i]);
  }
  append("shared", "invalidation", stats.shared);
  return lines;
}

}  // namespace rex::memory
