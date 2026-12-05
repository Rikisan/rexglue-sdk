/**
 * @file        graphics/shared_memory_ranges_test.cpp
 * @brief       Tests of shared memory batched requests and hot pages
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "shared_memory_test_utils.h"

using namespace rex::testing::graphics;

TEST_CASE("Batched byte ranges upload their page union once", "[graphics][memory]") {
  const bool skip_unchanged = GENERATE(false, true);
  FlagOverride hash_mode("shared_memory_skip_unchanged_uploads", skip_unchanged);
  auto& memory = rex::testing::GetTestMemory();
  Allocation allocation{const_cast<rex::memory::BaseHeap*>(memory.LookupHeap(0xA0000000))};
  REQUIRE(allocation.heap);
  REQUIRE(allocation.heap->Alloc(
      0x10000, 0x10000,
      rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
      rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, false,
      &allocation.address));
  auto* bytes = memory.TranslateVirtual<uint8_t*>(allocation.address);
  for (uint32_t i = 0; i < 0x10000; ++i) {
    bytes[i] = uint8_t(i * 17 + 3);
  }
  SnapshotMemory individual(memory), batched(memory);
  const uint32_t start = allocation.address - 0xA0000000;
  const uint32_t page = batched.page_size();
  REQUIRE(page * 4 <= 0x10000);
  const std::pair<uint32_t, uint32_t> ranges[] = {
      {start + 3 * page + 5, 9}, {start + 96, 31}, {start + 17, 19},
      {start + page - 4, 9},     {start + 17, 19}, {start + 2 * page, 0},
  };
  for (const auto& range : ranges) {
    REQUIRE(individual.RequestRange(range.first, range.second));
  }
  REQUIRE(batched.RequestRanges(ranges, sizeof(ranges) / sizeof(ranges[0])));
  CHECK(batched.pages == individual.pages);
  CHECK(batched.upload_calls == 1);
  CHECK(batched.uploaded_pages == 3);
  CHECK(individual.upload_calls > batched.upload_calls);
  CHECK_FALSE(batched.pages.contains((start / page) + 2));

  SECTION("Already valid pages are not requested again") {
    REQUIRE(batched.RequestRanges(ranges, sizeof(ranges) / sizeof(ranges[0])));
    CHECK(batched.upload_calls == 1);
  }
  SECTION("CPU writes still invalidate both snapshots") {
    {
      auto lock = rex::thread::global_critical_region::AcquireDirect();
      REQUIRE(memory.TriggerPhysicalMemoryCallbacks(std::move(lock), allocation.address, page, true,
                                                    true));
    }
    bytes[17] ^= 0xFF;
    for (const auto& range : ranges) {
      REQUIRE(individual.RequestRange(range.first, range.second));
    }
    REQUIRE(batched.RequestRanges(ranges, sizeof(ranges) / sizeof(ranges[0])));
    CHECK(batched.pages == individual.pages);
    CHECK(batched.pages.at(start / page)[17] == bytes[17]);
  }
  SECTION("An invalidation without changed bytes can reuse the upload") {
    {
      auto lock = rex::thread::global_critical_region::AcquireDirect();
      REQUIRE(memory.TriggerPhysicalMemoryCallbacks(std::move(lock), allocation.address, page, true,
                                                    true));
    }
    REQUIRE(batched.RequestRanges(ranges, sizeof(ranges) / sizeof(ranges[0])));
    CHECK(batched.upload_calls == (skip_unchanged ? 1 : 2));
    CHECK(batched.pages == individual.pages);
  }
}

TEST_CASE("Invalid and failed batch requests can be retried", "[graphics][memory]") {
  FlagOverride hash_mode("shared_memory_skip_unchanged_uploads", GENERATE(false, true));
  auto& memory = rex::testing::GetTestMemory();
  Allocation allocation{const_cast<rex::memory::BaseHeap*>(memory.LookupHeap(0xA0000000))};
  REQUIRE(allocation.heap);
  REQUIRE(allocation.heap->Alloc(
      0x10000, 0x10000,
      rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
      rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, false,
      &allocation.address));
  SnapshotMemory snapshot(memory);
  const uint32_t start = allocation.address - 0xA0000000;
  const std::pair<uint32_t, uint32_t> invalid[] = {
      {start, 16},
      {rex::graphics::SharedMemory::kBufferSize - 1, 2},
  };
  CHECK_FALSE(snapshot.RequestRanges(invalid, 2));
  CHECK(snapshot.upload_calls == 0);
  REQUIRE(snapshot.RequestRange(start, 16));
  {
    auto lock = rex::thread::global_critical_region::AcquireDirect();
    REQUIRE(memory.TriggerPhysicalMemoryCallbacks(std::move(lock), allocation.address,
                                                  snapshot.page_size(), true, true));
  }
  auto* bytes = memory.TranslateVirtual<uint8_t*>(allocation.address);
  bytes[0] ^= 0x5A;
  snapshot.fail_upload = true;
  CHECK_FALSE(snapshot.RequestRange(start, 16));
  snapshot.fail_upload = false;
  REQUIRE(snapshot.RequestRange(start, 16));
  CHECK(snapshot.upload_calls == 3);
  CHECK(snapshot.uploaded_pages == 2);
  CHECK(snapshot.pages.at(start / snapshot.page_size())[0] == bytes[0]);
}

TEST_CASE("A hot buffer page becomes watchable when used by a texture", "[graphics][memory]") {
  const bool indices_only = GENERATE(false, true);
  FlagOverride hot_mode("shared_memory_hot_pages", !indices_only);
  FlagOverride hot_index_mode("shared_memory_hot_index_pages", indices_only);
  FlagOverride hash_mode("shared_memory_skip_unchanged_uploads", GENERATE(false, true));
  auto& memory = rex::testing::GetTestMemory();
  Allocation allocation{const_cast<rex::memory::BaseHeap*>(memory.LookupHeap(0xA0000000))};
  REQUIRE(allocation.heap);
  REQUIRE(allocation.heap->Alloc(
      0x20000, 0x10000,
      rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
      rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, false,
      &allocation.address));
  bool watched_write = false;  // Outlives the snapshot and any pending callback.
  SnapshotMemory snapshot(memory);
  const uint32_t page = snapshot.page_size();
  const uint32_t start = allocation.address - 0xA0000000;
  REQUIRE(2 * page <= 0x20000);
  auto* bytes = memory.TranslateVirtual<uint8_t*>(allocation.address);
  std::fill_n(bytes, 2 * page, uint8_t(0));

  // Repeated CPU writes promote two buffer pages. Explicit notification
  // avoids relying on the test process's OS exception handler; a hot page
  // has no write watch, so the notification may legitimately do nothing.
  WriteBufferFrames(snapshot, memory, allocation.address, 2 * page,
                    indices_only ? rex::graphics::SharedMemory::RequestKind::kIndex
                                 : rex::graphics::SharedMemory::RequestKind::kVertex);
  REQUIRE_FALSE(snapshot.IsRangeValid(start, page));
  REQUIRE_FALSE(snapshot.IsRangeValid(start + page, page));

  // This write is not watched. Demotion must take fresh guest bytes rather
  // than the hot page's older shadow when the first texture load arrives.
  bytes[7] = 0xA5;
  snapshot.AdvanceHotPageSyncPoint();
  REQUIRE(snapshot.RequestRange(start, 16, rex::graphics::SharedMemory::RequestKind::kTexture));
  REQUIRE(snapshot.IsRangeValid(start, page));
  CHECK(snapshot.pages.at(start / page)[7] == 0xA5);
  CHECK_FALSE(snapshot.IsRangeValid(start + page, page));  // Unrelated buffer stays hot.

  // These are the validity check and write watch a loaded texture needs.
  auto watch = snapshot.WatchMemoryRange(
      start, page,
      [](const std::unique_lock<std::recursive_mutex>&, void* context, void*, uint64_t, bool) {
        *static_cast<bool*>(context) = true;
      },
      &watched_write, nullptr, 0);
  REQUIRE(watch != nullptr);
  {
    auto lock = rex::thread::global_critical_region::AcquireDirect();
    REQUIRE(memory.TriggerPhysicalMemoryCallbacks(std::move(lock), allocation.address, page, true,
                                                  true));
  }
  CHECK(watched_write);
  CHECK_FALSE(snapshot.IsRangeValid(start, page));
  bytes[7] = 0x5A;
  REQUIRE(snapshot.RequestRange(start, 16, rex::graphics::SharedMemory::RequestKind::kTexture));
  CHECK(snapshot.pages.at(start / page)[7] == 0x5A);
}

TEST_CASE("Index-only hot pages preserve ordinary vertex inputs", "[graphics][memory]") {
  using Kind = rex::graphics::SharedMemory::RequestKind;
  FlagOverride all_hot("shared_memory_hot_pages", false);
  FlagOverride index_hot("shared_memory_hot_index_pages", true);
  FlagOverride hashing("shared_memory_skip_unchanged_uploads", GENERATE(false, true));
  const auto initial_kind = GENERATE(Kind::kVertex, Kind::kIndex);
  auto& memory = rex::testing::GetTestMemory();
  Allocation allocation{const_cast<rex::memory::BaseHeap*>(memory.LookupHeap(0xA0000000))};
  REQUIRE(allocation.heap);
  REQUIRE(allocation.heap->Alloc(
      0x20000, 0x10000,
      rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
      rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, false,
      &allocation.address));
  SnapshotMemory snapshot(memory);
  const uint32_t page = snapshot.page_size();
  const uint32_t start = allocation.address - 0xA0000000;
  REQUIRE(2 * page <= 0x20000);
  WriteBufferFrames(snapshot, memory, allocation.address, 2 * page, initial_kind);
  if (initial_kind == Kind::kVertex) {
    CHECK(snapshot.IsRangeValid(start, 2 * page));  // Vertex pages never promote.
    return;
  }
  REQUIRE_FALSE(snapshot.IsRangeValid(start, page));
  REQUIRE_FALSE(snapshot.IsRangeValid(start + page, page));
  auto* bytes = memory.TranslateVirtual<uint8_t*>(allocation.address);
  bytes[7] = 0xA5;  // Unwatched hot index page, reused by a vertex buffer.
  snapshot.AdvanceHotPageSyncPoint();
  REQUIRE(snapshot.RequestRange(start, 16, Kind::kVertex));
  CHECK(snapshot.IsRangeValid(start, page));
  CHECK(snapshot.pages.at(start / page)[7] == 0xA5);
  CHECK_FALSE(snapshot.IsRangeValid(start + page, page));
}
