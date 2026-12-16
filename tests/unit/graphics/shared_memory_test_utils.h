/**
 * @file        graphics/shared_memory_test_utils.h
 * @brief       Shared memory test fixture
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/graphics/shared_memory.h>
#include <rex/cvar.h>
#include <rex/thread.h>

#include "test_memory.h"

namespace rex::testing::graphics {

struct FlagOverride {
  const char* name;
  std::string previous;
  FlagOverride(const char* flag, const std::string& value)
      : name(flag), previous(rex::cvar::GetFlagByName(flag)) {
    REQUIRE(rex::cvar::SetFlagByName(name, value));
  }
  FlagOverride(const char* flag, bool enabled)
      : FlagOverride(flag, std::string(enabled ? "true" : "false")) {}
  FlagOverride(const char* flag, const char* value) : FlagOverride(flag, std::string(value)) {}
  ~FlagOverride() { rex::cvar::SetFlagByName(name, previous); }
};

// Exercises the real range merging and CPU invalidation machinery. Only the
// GPU upload is replaced by a CPU snapshot; no Vulkan device is required.
class SnapshotMemory final : public rex::graphics::SharedMemory {
 public:
  explicit SnapshotMemory(rex::memory::Memory& memory) : SharedMemory(memory) {
    InitializeCommon();
    EnableHotPages();
    EnableUploadHashing();
  }
  void MarkGpuWritten(uint32_t start, uint32_t length) { MakeRangeValid(start, length, true); }
  using SharedMemory::IsHostPageGuestAccessible;
  uint32_t page_size() const { return uint32_t(1) << page_size_log2(); }
  uint32_t upload_calls = 0;
  uint32_t uploaded_pages = 0;
  bool fail_upload = false;
  std::unordered_map<uint32_t, std::vector<uint8_t>> pages;

 private:
  bool UploadRanges(const std::vector<std::pair<uint32_t, uint32_t>>& ranges) override {
    ++upload_calls;
    if (fail_upload) {
      return false;
    }
    for (const auto& [first, count] : ranges) {
      MakeUploadRangeValid(first * page_size(), count * page_size());
      for (uint32_t page = first; page < first + count; ++page) {
        auto& bytes = pages[page];
        bytes.resize(page_size());
        CopyPagesForUpload(bytes.data(), page, 1);
        ++uploaded_pages;
      }
    }
    return true;
  }
};

struct Allocation {
  rex::memory::BaseHeap* heap;
  uint32_t address = 0;
  ~Allocation() {
    if (address) {
      heap->Release(address, nullptr);
    }
  }
};

inline void WriteBufferFrames(SnapshotMemory& snapshot, rex::memory::Memory& memory,
                              uint32_t guest_address, uint32_t size,
                              rex::graphics::SharedMemory::RequestKind kind) {
  auto* bytes = memory.TranslateVirtual<uint8_t*>(guest_address);
  for (uint32_t frame = 0; frame < 4; ++frame) {
    snapshot.AdvanceHotPageFrame();
    snapshot.AdvanceHotPageSyncPoint();
    {
      auto lock = rex::thread::global_critical_region::AcquireDirect();
      memory.TriggerPhysicalMemoryCallbacks(std::move(lock), guest_address, size, true, true);
    }
    for (uint32_t offset = 0; offset < size; offset += snapshot.page_size()) {
      bytes[offset] = uint8_t(frame + 1);
    }
    REQUIRE(snapshot.RequestRange(guest_address - 0xA0000000, size, kind));
  }
}

}  // namespace rex::testing::graphics
