/**
 * @file        memory/memory_watch_stats_test.cpp
 * @brief       Tests of physical memory watch diagnostics
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>
#include <algorithm>

#include <rex/memory/utils.h>
#include <rex/system/memory_watch_stats.h>
#include <rex/system/xmemory.h>
#include <rex/thread.h>

#include "test_memory.h"

using namespace rex::memory;

TEST_CASE("Watch diagnostics distinguish same-frame rearming and aliases", "[memory][physical]") {
  MemoryWatchDiagnostics stats;
  stats.Reset(true, 4096);
  stats.Arm(0, MemoryWatchSource::kUploadHash, 3, 64);
  stats.Arm(0, MemoryWatchSource::kSharedMemory, 3, 64);
  stats.Arm(1, MemoryWatchSource::kUploadHash, 3, 64);
  auto first = stats.Take();
  CHECK(first.aliases[0].armed_pages == 2);
  CHECK(first.aliases[0].rearmed_pages == 1);
  CHECK(first.aliases[1].rearmed_pages == 0);
  CHECK(first.sources[size_t(MemoryWatchSource::kSharedMemory)].rearmed_pages == 1);
  // Taking a window does not erase the current frame's history.
  stats.Arm(0, MemoryWatchSource::kUploadHash, 3, 64);
  CHECK(stats.Take().aliases[0].rearmed_pages == 1);
  stats.AdvanceFrame();
  stats.Arm(0, MemoryWatchSource::kUploadHash, 3, 64);
  CHECK(stats.Take().aliases[0].rearmed_pages == 0);
}

TEST_CASE("Watch diagnostics separate requests from OS protection", "[memory][physical]") {
  MemoryWatchDiagnostics stats;
  stats.Reset(true, 4096);
  stats.Request(2, MemoryWatchSource::kUploadHash, 9);
  stats.AlreadyArmed(2, MemoryWatchSource::kUploadHash);
  stats.Protect(2, MemoryWatchSource::kUploadHash, MemoryWatchOperation::kWriteProtect, 8, 100,
                true);
  stats.Protect(2, MemoryWatchSource::kOther, MemoryWatchOperation::kRestore, 2, 20, false);
  stats.Invalidate(2, 1, 16, false, false);
  stats.SharedInvalidation(1, 64, 12, 0, false);
  const auto snapshot = stats.Take();
  CHECK(snapshot.aliases[2].requests == 1);
  CHECK(snapshot.aliases[2].requested_pages == 9);
  CHECK(snapshot.aliases[2].already_armed_pages == 1);
  CHECK(snapshot.aliases[2].write_calls == 1);
  CHECK(snapshot.aliases[2].write_pages == 8);
  CHECK(snapshot.aliases[2].protect_ticks == 120);
  CHECK(snapshot.aliases[2].failures == 1);
  CHECK(snapshot.aliases[2].unwatched_pages == 16);
  CHECK(snapshot.shared.unwatched_pages == 64);  // Before the callback intersection.
  CHECK(snapshot.shared.valid_pages == 12);
  CHECK(FormatMemoryWatchStats(snapshot, 2, 1000).front() == "config; page bytes 4096, frames 2");
  const auto long_window = FormatMemoryWatchStats(snapshot, 10000, 1000);
  CHECK(std::any_of(long_window.begin(), long_window.end(), [](const auto& line) {
    return line.starts_with("alias E;") && line.find("failures 1,") != std::string::npos;
  }));
  CHECK(stats.Take().aliases[2].write_calls == 0);
}

TEST_CASE("Disabled watch diagnostics keep no counters", "[memory][physical]") {
  MemoryWatchDiagnostics stats;
  stats.Reset(false, 4096);
  stats.Arm(0, MemoryWatchSource::kOther, 0, 0);  // No page storage accessed.
  stats.Request(0, MemoryWatchSource::kOther, 1);
  stats.Protect(0, MemoryWatchSource::kOther, MemoryWatchOperation::kWriteProtect, 1, 5, true);
  stats.SharedInvalidation(1, 64, 5, 0, false);
  const auto snapshot = stats.Take();
  CHECK(snapshot.aliases[0].armed_pages == 0);
  CHECK(snapshot.aliases[0].write_calls == 0);
  CHECK(snapshot.shared.invalidations == 0);
  CHECK(FormatMemoryWatchStats(snapshot, 1, 1000).empty());
}

TEST_CASE("Arming an existing physical watch performs no extra protection", "[memory][physical]") {
  auto& memory = rex::testing::GetTestMemory();
  struct RestoreStats {
    Memory& memory;
    bool enabled;
    ~RestoreStats() { memory.SetMemoryWatchStatsEnabled(enabled); }
  } restore{memory, memory.memory_watch_stats_enabled()};
  memory.SetMemoryWatchStatsEnabled(true);
  auto* heap = const_cast<BaseHeap*>(memory.LookupHeap(0xA0000000));
  REQUIRE(heap);
  struct Release {
    BaseHeap* heap;
    uint32_t address = 0;
    ~Release() {
      if (address)
        heap->Release(address, nullptr);
    }
  } allocation{heap};
  REQUIRE(heap->Alloc(0x10000, 0x10000, kMemoryAllocationReserve | kMemoryAllocationCommit,
                      kMemoryProtectRead | kMemoryProtectWrite, false, &allocation.address));
  const uint32_t physical = allocation.address - 0xA0000000;
  memory.TakeMemoryWatchStats();
  memory.EnablePhysicalMemoryAccessCallbacks(physical, 4096, true, false,
                                             MemoryWatchSource::kUploadHash);
  const auto first = memory.TakeMemoryWatchStats();
  REQUIRE(first.aliases[0].write_calls > 0);
  CHECK(first.sources[size_t(MemoryWatchSource::kUploadHash)].write_calls > 0);
  memory.EnablePhysicalMemoryAccessCallbacks(physical, 4096, true, false,
                                             MemoryWatchSource::kUploadHash);
  const auto repeated = memory.TakeMemoryWatchStats();
  CHECK(repeated.aliases[0].write_calls == 0);
  CHECK(repeated.aliases[0].already_armed_pages > 0);
  {
    auto lock = rex::thread::global_critical_region::AcquireDirect();
    REQUIRE(memory.TriggerPhysicalMemoryCallbacks(std::move(lock), allocation.address, 4096, true,
                                                  true));
  }
  memory.EnablePhysicalMemoryAccessCallbacks(physical, 4096, true, false);
  const auto rearmed = memory.TakeMemoryWatchStats();
  CHECK(rearmed.aliases[0].write_calls > 0);
  CHECK(rearmed.aliases[0].rearmed_pages > 0);
  CHECK(rearmed.aliases[0].restore_calls > 0);
  CHECK(rearmed.aliases[0].failures == 0);
}

TEST_CASE("Re-arming a range visits its unarmed pages only, one protection per run",
          "[memory][physical]") {
  auto& memory = rex::testing::GetTestMemory();
  struct RestoreStats {
    Memory& memory;
    bool enabled;
    ~RestoreStats() { memory.SetMemoryWatchStatsEnabled(enabled); }
  } restore{memory, memory.memory_watch_stats_enabled()};
  memory.SetMemoryWatchStatsEnabled(true);
  auto* heap = const_cast<BaseHeap*>(memory.LookupHeap(0xA0000000));
  REQUIRE(heap);
  struct Release {
    BaseHeap* heap;
    uint32_t address = 0;
    ~Release() {
      if (address)
        heap->Release(address, nullptr);
    }
  } allocation{heap};
  // Several blocks of 64 host pages, so whole armed blocks and partial ones are
  // both crossed.
  constexpr uint32_t kSize = 0x100000;
  REQUIRE(heap->Alloc(kSize, kSize, kMemoryAllocationReserve | kMemoryAllocationCommit,
                      kMemoryProtectRead | kMemoryProtectWrite, false, &allocation.address));
  const uint32_t physical = allocation.address - 0xA0000000;
  const uint32_t page = uint32_t(rex::memory::page_size());
  const uint32_t pages = kSize / page;
  REQUIRE(pages > 130);

  memory.TakeMemoryWatchStats();
  memory.EnablePhysicalMemoryAccessCallbacks(physical, kSize, true, false,
                                             MemoryWatchSource::kUploadHash);
  const auto first = memory.TakeMemoryWatchStats();
  CHECK(first.aliases[0].armed_pages == pages);
  CHECK(first.aliases[0].write_calls == 1);
  CHECK(first.aliases[0].write_pages == pages);

  // Two pages written, far apart (different blocks), lose their watch.
  const uint32_t written[] = {3, pages - 5};
  for (uint32_t written_page : written) {
    auto lock = rex::thread::global_critical_region::AcquireDirect();
    REQUIRE(memory.TriggerPhysicalMemoryCallbacks(
        std::move(lock), allocation.address + written_page * page, page, true, true));
  }
  memory.TakeMemoryWatchStats();

  // The whole range asked again: only the two are armed, as two runs.
  memory.EnablePhysicalMemoryAccessCallbacks(physical, kSize, true, false,
                                             MemoryWatchSource::kUploadHash);
  const auto again = memory.TakeMemoryWatchStats();
  CHECK(again.aliases[0].armed_pages == 2);
  CHECK(again.aliases[0].already_armed_pages == pages - 2);
  CHECK(again.aliases[0].write_calls == 2);
  CHECK(again.aliases[0].write_pages == 2);
  CHECK(again.aliases[0].failures == 0);

  // Two neighbours written: one run of two pages.
  for (uint32_t written_page : {uint32_t(70), uint32_t(71)}) {
    auto lock = rex::thread::global_critical_region::AcquireDirect();
    REQUIRE(memory.TriggerPhysicalMemoryCallbacks(
        std::move(lock), allocation.address + written_page * page, page, true, true));
  }
  memory.TakeMemoryWatchStats();
  memory.EnablePhysicalMemoryAccessCallbacks(physical, kSize, true, false,
                                             MemoryWatchSource::kUploadHash);
  const auto neighbours = memory.TakeMemoryWatchStats();
  CHECK(neighbours.aliases[0].write_calls == 1);
  CHECK(neighbours.aliases[0].write_pages == 2);
}
