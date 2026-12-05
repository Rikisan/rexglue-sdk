/**
 * @file        graphics/register_draw.h
 * @brief       Ordered register/draw batches: wire format and validation
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Generic ordered register runs followed by one ordinary PM4_DRAW_INDX.
// Payload is owned by the command stream. No title addresses or host pointers.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace rex::graphics::draw {
inline constexpr uint32_t kOpcode = 0x67;
inline constexpr uint32_t kVersion = 1;
inline constexpr size_t kMaxWords = 4096;
inline constexpr uint32_t kRegisterCount = 0x5003;

// Validation consumes a COPY of the reader, before any register is changed.
// Reader supplies host-endian Read() and Skip(word_count). The wire body uses
// type-0 runs, optional type-2 padding and exactly one final DRAW_INDX packet.
// No arbitrary PM4, jumps, shaders, synchronization or nested batches.
template <typename Reader>
bool Validate(Reader reader, size_t remaining) {
  if (!remaining || remaining > kMaxWords)
    return false;
  while (remaining) {
    const uint32_t header = reader.Read();
    --remaining;
    if (header == 0x80000000u)
      continue;
    const uint32_t count = ((header >> 16) & 0x3FFF) + 1;
    if (count > remaining)
      return false;
    if ((header >> 30) == 0) {
      const uint32_t first = header & 0x7FFF;
      if (!header || (header & 0x8000) || first + count > kRegisterCount)
        return false;
      reader.Skip(count);
      remaining -= count;
      continue;
    }
    // Both predicated and unconditional draws are supported. The predicate
    // applies to the draw only; preceding register writes always execute.
    if ((header != 0xC0012200u && header != 0xC0012201u && header != 0xC0032200u &&
         header != 0xC0032201u) ||
        remaining != count)
      return false;
    reader.Read();  // VIZ token, interpreted by the existing draw executor.
    const uint32_t initiator = reader.Read();
    const uint32_t source = (initiator >> 6) & 3;
    return (count == 2 && source == 2) || (count == 4 && source == 0);
  }
  return false;
}

struct SpanReader {
  std::span<const uint32_t> words;
  uint32_t Read() {
    const auto value = words.front();
    words = words.subspan(1);
    return value;
  }
  void Skip(size_t count) { words = words.subspan(count); }
};

inline bool Validate(std::span<const uint32_t> words) {
  return Validate(SpanReader{words}, words.size());
}
}  // namespace rex::graphics::draw
