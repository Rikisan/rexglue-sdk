/**
 * @file        rex/system/file_segments.h
 * @brief       The page segments of NtReadFileScatter / NtWriteFileGather
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <cstdint>

namespace rex::system {

// A scatter read or gather write names its buffer as an array of segment
// pointers (FILE_SEGMENT_ELEMENT, a guest pointer each), every segment one
// 4 KiB page; only the last one may be partly used.
inline constexpr uint32_t kFileSegmentSize = 4096;

constexpr uint32_t FileSegmentCount(uint32_t length) {
  return length / kFileSegmentSize + uint32_t(length % kFileSegmentSize != 0);
}

// The bytes of segment `index` of a transfer of `length` bytes.
constexpr uint32_t FileSegmentLength(uint32_t length, uint32_t index) {
  uint64_t start = uint64_t(index) * kFileSegmentSize;
  if (start >= length) {
    return 0;
  }
  return uint32_t(std::min<uint64_t>(length - start, kFileSegmentSize));
}

}  // namespace rex::system
