/**
 * @file        graphics/register_draw_writer.h
 * @brief       Ordered register/draw batches: allocation-free producer
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Allocation-free producer for the register_draw.h contract or equivalent PM4.
// Caller supplies storage and owns guest layout, eligibility and state commit.
#pragma once

#include <bit>
#include <cstring>
#include <rex/graphics/register_draw.h>

namespace rex::graphics::draw {
class Writer {
 public:
  Writer(std::span<uint32_t> storage, uint32_t stream_address)
      : storage_(storage), address_(stream_address) {}

  bool Append(uint32_t value) {
    if (size_ == storage_.size())
      return valid_ = false;
    storage_[size_++] = value;
    return true;
  }

  // Bits are MSB first. Each bit selects stride consecutive registers.
  // Source is big-endian, with the same stride as the register groups.
  // Alignment describes the first value's guest address (1 or 16 bytes).
  bool Registers(uint64_t mask, uint32_t first, uint32_t stride, const uint8_t* source,
                 uint32_t alignment = 1) {
    if (!stride || stride > kRegisterCount || (alignment != 1 && alignment != 16))
      return valid_ = false;
    uint32_t group = 0;
    while (mask) {
      const uint32_t skip = std::countl_zero(mask);
      group += skip;
      mask <<= skip;
      const uint32_t run = std::countl_one(mask);
      const uint32_t count = run * stride;
      const uint64_t index = uint64_t(first) + uint64_t(group) * stride;
      if (count > 0x4000 || index + count > kRegisterCount)
        return valid_ = false;
      while ((uint64_t(address_) + size_ * 4 + 4) % alignment) {
        if (!Append(0x80000000))
          return false;
      }
      const uint32_t header = ((count - 1) << 16) | uint32_t(index);
      if (!header)
        return valid_ = false;  // A zero PM4 word is padding, not a register write.
      if (!Append(header))
        return false;
      for (uint32_t i = 0; i < count; ++i) {
        uint32_t value;
        std::memcpy(&value, source + (size_t(group) * stride + i) * 4, 4);
        if constexpr (std::endian::native == std::endian::little)
          value = std::byteswap(value);
        if (!Append(value))
          return false;
      }
      group += run;
      mask = run == 64 ? 0 : mask << run;
    }
    return valid_;
  }

  bool Draw(std::span<const uint32_t> args, bool predicated = true) {
    if (args.size() != 2 && args.size() != 4)
      return valid_ = false;
    if (!Append(0xC0002200u | (uint32_t(args.size() - 1) << 16) | uint32_t(predicated)))
      return false;
    for (auto value : args)
      if (!Append(value))
        return false;
    return valid_;
  }

  bool valid() const { return valid_; }
  std::span<const uint32_t> words() const { return storage_.first(size_); }

 private:
  std::span<uint32_t> storage_;
  uint32_t address_;
  size_t size_ = 0;
  bool valid_ = true;
};

// Compact the verified PM4 description into one owned ordered packet. Type-2
// alignment padding is unnecessary inside the batch. Never mutates the input.
inline size_t Encode(std::span<const uint32_t> body, std::span<uint32_t> output) {
  if (!Validate(body) || output.size() < 2)
    return 0;
  size_t cursor = 2;
  output[1] = kVersion;
  for (size_t i = 0; i < body.size();) {
    const auto header = body[i++];
    if (header == 0x80000000u)
      continue;
    const size_t count = ((header >> 16) & 0x3FFF) + 1;
    if (cursor + count + 1 > output.size())
      return 0;
    output[cursor++] = header;
    for (size_t end = i + count; i < end; ++i)
      output[cursor++] = body[i];
  }
  output[0] = 0xC0000000u | (uint32_t(cursor - 2) << 16) | (kOpcode << 8);
  return cursor;
}
}  // namespace rex::graphics::draw
