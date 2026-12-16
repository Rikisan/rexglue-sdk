/**
 * @file        core/memory_protect_test.cpp
 * @brief       Tests that rex::memory::Protect takes an address inside a page, as VirtualProtect does
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <catch2/catch_test_macros.hpp>

#include <cstdint>

#include <rex/memory/utils.h>
#include <rex/platform.h>

using rex::memory::PageAccess;

TEST_CASE("Protect rounds an unaligned range out to whole host pages", "[memory]") {
  const size_t page = rex::memory::page_size();
  auto* base = static_cast<uint8_t*>(rex::memory::AllocFixed(
      nullptr, page * 3, rex::memory::AllocationType::kReserveCommit, PageAccess::kReadWrite));
  REQUIRE(base);

  // From the middle of the first page to just past the start of the second.
  PageAccess old_access = PageAccess::kNoAccess;
  CHECK(rex::memory::Protect(base + page / 2, page / 2 + 1, PageAccess::kReadOnly, &old_access));
  CHECK(old_access == PageAccess::kReadWrite);

  for (size_t i = 0; i < 2; ++i) {
    size_t length = page;
    PageAccess access = PageAccess::kNoAccess;
    REQUIRE(rex::memory::QueryProtect(base + i * page, length, access));
    CHECK(access == PageAccess::kReadOnly);
  }
  size_t length = page;
  PageAccess access = PageAccess::kNoAccess;
  REQUIRE(rex::memory::QueryProtect(base + 2 * page, length, access));
  CHECK(access == PageAccess::kReadWrite);

  CHECK(rex::memory::Protect(base + page / 2, 1, PageAccess::kReadWrite));
  // VirtualFree releases with length 0, munmap needs the length.
  CHECK(rex::memory::DeallocFixed(base, REX_PLATFORM_WIN32 ? 0 : page * 3,
                                  rex::memory::DeallocationType::kRelease));
}
