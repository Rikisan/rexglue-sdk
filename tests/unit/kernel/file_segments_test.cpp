/**
 * @file        kernel/file_segments_test.cpp
 * @brief       The page segments of NtReadFileScatter / NtWriteFileGather
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>

#include <catch2/catch_test_macros.hpp>

#include <rex/system/file_segments.h>

using rex::system::FileSegmentCount;
using rex::system::FileSegmentLength;
using rex::system::kFileSegmentSize;

TEST_CASE("A gather write uses whole pages but for the last", "[kernel][files]") {
  CHECK(kFileSegmentSize == 4096);
  CHECK(FileSegmentCount(0) == 0);
  CHECK(FileSegmentCount(1) == 1);
  CHECK(FileSegmentCount(4096) == 1);
  CHECK(FileSegmentCount(4097) == 2);
  CHECK(FileSegmentCount(3 * 4096) == 3);

  // 10000 bytes: 4096, 4096, 1808.
  CHECK(FileSegmentLength(10000, 0) == 4096);
  CHECK(FileSegmentLength(10000, 1) == 4096);
  CHECK(FileSegmentLength(10000, 2) == 1808);
  CHECK(FileSegmentLength(10000, 3) == 0);
  // A short write is one partial page.
  CHECK(FileSegmentLength(100, 0) == 100);
  // Exactly whole pages.
  CHECK(FileSegmentLength(8192, 1) == 4096);
  CHECK(FileSegmentLength(8192, 2) == 0);
}

TEST_CASE("Gather segments add up to the length", "[kernel][files]") {
  for (uint32_t length : {0u, 1u, 4095u, 4096u, 4097u, 65536u, 1000000u}) {
    uint64_t total = 0;
    for (uint32_t i = 0; i < FileSegmentCount(length); ++i) {
      uint32_t segment = FileSegmentLength(length, i);
      CHECK(segment > 0);
      CHECK(segment <= kFileSegmentSize);
      total += segment;
    }
    CHECK(total == length);
  }
}

TEST_CASE("The largest gather length doesn't overflow", "[kernel][files]") {
  CHECK(FileSegmentCount(0xFFFFFFFFu) == 0x100000u);
  CHECK(FileSegmentLength(0xFFFFFFFFu, 0xFFFFFu) == 4095u);
  CHECK(FileSegmentLength(0xFFFFFFFFu, 0x100000u) == 0u);
  CHECK(FileSegmentLength(0xFFFFFFFFu, 0xFFFFFFFFu) == 0u);
}
