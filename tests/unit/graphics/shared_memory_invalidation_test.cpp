/**
 * @file        graphics/shared_memory_invalidation_test.cpp
 * @brief       Tests of shared memory CPU-write invalidation
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "shared_memory_test_utils.h"
#include <rex/system/xmemory_read_watch.h>

using namespace rex::testing::graphics;

TEST_CASE("Invalidation policy never narrows a write crossing page blocks", "[graphics][memory]") {
  const int log2 = GENERATE(0, 4, 6);
  FlagOverride expansion("shared_memory_invalidation_page_log2", std::to_string(log2));
  auto& memory = rex::testing::GetTestMemory();
  Allocation allocation{const_cast<rex::memory::BaseHeap*>(memory.LookupHeap(0xA0000000))};
  REQUIRE(allocation.heap);
  const uint32_t page = uint32_t(rex::memory::page_size());
  REQUIRE(allocation.heap->Alloc(
      128 * page, 128 * page,
      rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
      rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, false,
      &allocation.address));
  SnapshotMemory snapshot(memory);
  const uint32_t start = allocation.address - 0xA0000000;
  REQUIRE(snapshot.RequestRange(start, 128 * page));
  auto affected = snapshot.MemoryInvalidationCallback(start + 61 * page + 3, 6 * page, false);
  const uint32_t mask = (uint32_t(1) << log2) - 1;
  CHECK(affected.first == start + (61 & ~mask) * page);
  CHECK(affected.second == (((67 | mask) - (61 & ~mask)) + 1) * page);
  for (uint32_t i = 61; i <= 67; ++i) {
    CHECK_FALSE(snapshot.IsRangeValid(start + i * page, page));
  }
}

TEST_CASE("CPU invalidation expansion retains neighbouring GPU copies", "[graphics][memory]") {
  const int log2 = GENERATE(0, 4, 6);
  FlagOverride expansion("shared_memory_invalidation_page_log2", std::to_string(log2));
  FlagOverride hashing("shared_memory_skip_unchanged_uploads", GENERATE(false, true));
  FlagOverride hot("shared_memory_hot_pages", false);
  FlagOverride hot_indices("shared_memory_hot_index_pages", false);
  auto& memory = rex::testing::GetTestMemory();
  Allocation allocation{const_cast<rex::memory::BaseHeap*>(memory.LookupHeap(0xA0000000))};
  REQUIRE(allocation.heap);
  // Align to the full 64-system-page block even on 64KB-page hosts.
  const uint32_t page = uint32_t(rex::memory::page_size());
  const uint32_t size = 128 * page;
  REQUIRE(allocation.heap->Alloc(
      size, size, rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
      rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, false,
      &allocation.address));
  SnapshotMemory snapshot(memory);
  const uint32_t start = allocation.address - 0xA0000000;
  const uint32_t first = start / page;
  REQUIRE((first & 63) == 0);
  const uint32_t touched = start + 20 * page;
  REQUIRE(snapshot.RequestRange(start, 64 * page));
  snapshot.MarkGpuWritten(start + 18 * page, page);
  snapshot.MarkGpuWritten(start + 25 * page, page);

  SECTION("Expansion stops at GPU-written pages") {
    auto affected = snapshot.MemoryInvalidationCallback(touched, 1, false);
    const uint32_t expected_first = log2 == 0 ? 20 : 19;
    const uint32_t expected_last = log2 == 0 ? 20 : 24;
    CHECK(affected.first == start + expected_first * page);
    CHECK(affected.second == (expected_last - expected_first + 1) * page);
    CHECK(snapshot.IsRangeValid(start + 18 * page, page));
    CHECK(snapshot.IsRangeValid(start + 25 * page, page));
    CHECK_FALSE(snapshot.IsRangeValid(touched, page));
  }
  SECTION("Exact writes never expand and can invalidate GPU data") {
    auto affected = snapshot.MemoryInvalidationCallback(start + 18 * page, 1, true);
    CHECK(affected.first == start + 18 * page);
    CHECK(affected.second == page);
    CHECK_FALSE(snapshot.IsRangeValid(start + 18 * page, page));
    CHECK(snapshot.IsRangeValid(touched, page));
  }
}

TEST_CASE("Narrow physical write invalidation keeps fresh uploads and range watches",
          "[graphics][memory]") {
  const int log2 = GENERATE(0, 4, 6);
  FlagOverride expansion("shared_memory_invalidation_page_log2", std::to_string(log2));
  const bool skip_hash = GENERATE(false, true);
  const bool read_watch = GENERATE(false, true);
  FlagOverride hashing("shared_memory_skip_unchanged_uploads", skip_hash);
  auto& memory = rex::testing::GetTestMemory();
  Allocation allocation{const_cast<rex::memory::BaseHeap*>(memory.LookupHeap(0xA0000000))};
  REQUIRE(allocation.heap);
  const uint32_t page = uint32_t(rex::memory::page_size());
  const uint32_t size = 128 * page;
  REQUIRE(allocation.heap->Alloc(
      size, size, rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
      rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, false,
      &allocation.address));
  bool watched_write = false;
  SnapshotMemory snapshot(memory);
  const uint32_t start = allocation.address - 0xA0000000;
  auto* bytes = memory.TranslateVirtual<uint8_t*>(allocation.address);
  std::fill_n(bytes, size, uint8_t(0));
  REQUIRE(snapshot.RequestRange(start, 64 * page));
  struct ReadWatchCleanup {
    rex::memory::Memory& memory;
    uint32_t physical, size;
    ~ReadWatchCleanup() {
      if (size)
        rex::memory::DisablePhysicalMemoryReadWatch(memory, physical, size);
    }
  } read_cleanup{memory, start + 23 * page, read_watch ? page : 0};
  if (read_watch) {
    rex::memory::EnablePhysicalMemoryReadWatch(memory, start + 23 * page, page);
  }

  REQUIRE(snapshot.WatchMemoryRange(
              start + 20 * page, page,
              [](const std::unique_lock<std::recursive_mutex>&, void* context, void*, uint64_t,
                 bool) { *static_cast<bool*>(context) = true; },
              &watched_write, nullptr, 0) != nullptr);
  {
    auto lock = rex::thread::global_critical_region::AcquireDirect();
    REQUIRE(memory.TriggerPhysicalMemoryCallbacks(std::move(lock), allocation.address + 20 * page,
                                                  1, true, false));
  }
  CHECK(watched_write);
  if (read_watch) {
    auto lock = rex::thread::global_critical_region::AcquireDirect();
    CHECK(rex::memory::IsPhysicalMemoryReadWatched(memory, start + 23 * page));
    size_t bytes = page;
    rex::memory::PageAccess access{};
    REQUIRE(rex::memory::QueryProtect(memory.TranslateVirtual(allocation.address + 23 * page),
                                      bytes, access));
    CHECK(access == rex::memory::PageAccess::kNoAccess);
  }

  CHECK_FALSE(snapshot.IsRangeValid(start + 20 * page, page));
  CHECK(snapshot.IsRangeValid(start, page) == (log2 != 6));
  const uint32_t previous_uploads = snapshot.uploaded_pages;
  bytes[20 * page + 7] = 0xA5;
  REQUIRE(snapshot.RequestRange(start, 64 * page));
  CHECK(snapshot.pages.at(start / page + 20)[7] == 0xA5);
  const uint32_t invalidated = uint32_t(1) << log2;
  CHECK(snapshot.uploaded_pages - previous_uploads == (skip_hash ? 1 : invalidated));
  // Every range is valid again, regardless of hashing and expansion policy.
  CHECK(snapshot.IsRangeValid(start, 64 * page));
}

TEST_CASE("The upload range check reads the guest pages of a host page", "[graphics][memory]") {
  auto& memory = rex::testing::GetTestMemory();
  Allocation allocation{const_cast<rex::memory::BaseHeap*>(memory.LookupHeap(0xA0000000))};
  REQUIRE(allocation.heap);
  const uint32_t page = uint32_t(rex::memory::page_size());
  const uint32_t size = 128 * page;
  REQUIRE(allocation.heap->Alloc(
      size, size, rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
      rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, false,
      &allocation.address));
  SnapshotMemory snapshot(memory);
  const uint32_t first = (allocation.address - 0xA0000000) / page;
  CHECK(snapshot.IsHostPageGuestAccessible(first));
  CHECK(snapshot.IsHostPageGuestAccessible(first + 127));
  REQUIRE(allocation.heap->Release(allocation.address, nullptr));
  allocation.address = 0;
  CHECK_FALSE(snapshot.IsHostPageGuestAccessible(first));
  CHECK_FALSE(snapshot.IsHostPageGuestAccessible(first + 127));
}
