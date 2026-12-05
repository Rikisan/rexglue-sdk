/**
 * @file        graphics/register_draw_test.cpp
 * @brief       Tests of the ordered register/draw contract
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <rex/graphics/register_draw_writer.h>
#include <rex/graphics/packet_disassembler.h>
#include <rex/memory/ring_buffer.h>

namespace draw = rex::graphics::draw;
namespace {
std::vector<uint8_t> BigEndian(size_t count) {
  std::vector<uint8_t> bytes(count * 4);
  for (size_t i = 0; i < count; ++i) {
    const uint32_t value = uint32_t(i) ^ 0x1234ABCD;
    for (unsigned b = 0; b < 4; ++b)
      bytes[i * 4 + b] = uint8_t(value >> (24 - b * 8));
  }
  return bytes;
}
std::vector<uint32_t> Operations(std::span<const uint32_t> words) {
  std::vector<uint32_t> result;
  for (size_t i = 0; i < words.size();) {
    const uint32_t header = words[i++];
    if (header == 0x80000000)
      continue;
    result.push_back(header);
    const size_t count = ((header >> 16) & 0x3FFF) + 1;
    for (size_t end = i + count; i < end; ++i)
      result.push_back(words[i]);
  }
  return result;
}
}  // namespace

TEST_CASE("Register draw supports unrelated producers without a title layout", "[graphics][draw]") {
  const auto source = BigEndian(64 * 16);
  for (const uint32_t start : {0x1000u, 0x1004u, 0x1008u, 0x100Cu}) {
    for (const bool second_producer : {false, true}) {
      std::array<uint32_t, 4096> body{}, encoded{};
      draw::Writer writer(body, start);
      // Producer A: sparse scalar state and 16-word constant groups.
      // Producer B: a six-word resource descriptor layout, different register
      // region and unconditional indexed draw. Neither knows any game address.
      if (!second_producer) {
        REQUIRE(writer.Registers(0xB800000000000003ull, 0x2000, 1, source.data()));
        REQUIRE(writer.Registers(0x8000000000000001ull, 0x4000, 16, source.data(), 16));
        const uint32_t args[] = {0, 0x00030084};
        REQUIRE(writer.Draw(args));
      } else {
        REQUIRE(writer.Registers(0xC000000000000001ull, 0x4800, 6, source.data()));
        const uint32_t args[] = {0x101, 0x00060804, 0x1234560, 0x4000000C};
        REQUIRE(writer.Draw(args, false));
      }
      REQUIRE(draw::Validate(writer.words()));
      const auto count = draw::Encode(writer.words(), encoded);
      REQUIRE(count > 2);
      REQUIRE(encoded[1] == draw::kVersion);
      REQUIRE(((encoded[0] >> 8) & 0x7F) == draw::kOpcode);
      REQUIRE(((encoded[0] >> 16) & 0x3FFF) + 2 == count);
      const auto compact = std::span(encoded).subspan(2, count - 2);
      REQUIRE(draw::Validate(compact));
      REQUIRE(Operations(compact) == Operations(writer.words()));
    }
  }
}

TEST_CASE("Register draw handles all 64 dirty bits and bounds without undefined shifts",
          "[graphics][draw]") {
  const auto source = BigEndian(1024);
  std::array<uint32_t, 1100> words{};
  draw::Writer writer(words, 0x2004);
  REQUIRE(writer.Registers(~uint64_t(0), 0x4000, 16, source.data(), 16));
  const uint32_t args[] = {0, 0x00100084};
  REQUIRE(writer.Draw(args));
  REQUIRE(writer.valid());
  REQUIRE(draw::Validate(writer.words()));
  REQUIRE(writer.words()[0] == 0x80000000);
  REQUIRE(writer.words()[2] == 0x03FF4000);
  REQUIRE(writer.words()[3] == 0x1234ABCD);
  REQUIRE(writer.words()[1026] == (1023 ^ 0x1234ABCD));

  draw::Writer tiny(std::span(words).first(2), 0);
  REQUIRE_FALSE(tiny.Registers(~uint64_t(0), 0x4000, 16, source.data()));
  REQUIRE_FALSE(tiny.valid());
  draw::Writer overflow(words, 0);
  REQUIRE_FALSE(overflow.Registers(0xC000000000000000ull, 0x5002, 1, source.data()));
}

TEST_CASE("Register draw rejects incomplete or side effect packets before execution",
          "[graphics][draw]") {
  const uint32_t good[] = {0x00012000, 0xCAFE, 0xBEEF, 0xC0012201, 0, 0x30084};
  REQUIRE(draw::Validate(std::span(good)));
  for (size_t count = 0; count < std::size(good); ++count)
    REQUIRE_FALSE(draw::Validate(std::span(good).first(count)));
  const uint32_t no_draw[] = {0x2000, 123};
  const uint32_t write_one[] = {0xA000, 123, 0xC0012201, 0, 0x30084};
  const uint32_t out_of_range[] = {0x00015002, 1, 2, 0xC0012201, 0, 0x30084};
  const uint32_t wait[] = {0xC0003C00, 0, 0xC0012201, 0, 0x30084};
  const uint32_t nested[] = {0xC0006700, 1, 0xC0012201, 0, 0x30084};
  const uint32_t wrong_source[] = {0xC0012201, 0, 0x30004};
  const uint32_t trailing[] = {0xC0012201, 0, 0x30084, 0x80000000};
  REQUIRE_FALSE(draw::Validate(std::span(no_draw)));
  REQUIRE_FALSE(draw::Validate(std::span(write_one)));
  REQUIRE_FALSE(draw::Validate(std::span(out_of_range)));
  REQUIRE_FALSE(draw::Validate(std::span(wait)));
  REQUIRE_FALSE(draw::Validate(std::span(nested)));
  REQUIRE_FALSE(draw::Validate(std::span(wrong_source)));
  REQUIRE_FALSE(draw::Validate(std::span(trailing)));
  std::array<uint32_t, 2> too_small{};
  REQUIRE(draw::Encode(good, too_small) == 0);
}

TEST_CASE("Register draw traces retain one draw and ordered register actions", "[graphics][draw]") {
  const uint32_t body[] = {0x00012000, 0xCAFE, 0xBEEF, 0xC0012201, 0, 0x30084};
  std::array<uint32_t, 16> encoded{};
  const auto count = draw::Encode(body, encoded);
  REQUIRE(count > 0);
  std::vector<uint8_t> bytes(count * 4);
  for (size_t i = 0; i < count; ++i)
    for (unsigned b = 0; b < 4; ++b)
      bytes[i * 4 + b] = uint8_t(encoded[i] >> (24 - b * 8));
  using rex::graphics::PacketCategory;
  using rex::graphics::PacketDisassembler;
  REQUIRE(PacketDisassembler::GetPacketCategory(bytes.data()) == PacketCategory::kDraw);
  rex::graphics::PacketInfo info{};
  REQUIRE(PacketDisassembler::DisasmPacket(bytes.data(), &info));
  REQUIRE(info.count == count);
  REQUIRE(info.type_info->category == PacketCategory::kDraw);
  REQUIRE(info.actions.size() == 2);
  REQUIRE(info.actions[0].register_write.index == 0x2000);
  REQUIRE(info.actions[0].register_write.value == 0xCAFE);
  REQUIRE(info.actions[1].register_write.index == 0x2001);
  REQUIRE(info.actions[1].register_write.value == 0xBEEF);
  bytes[3] ^= 1;  // An outer predicate could incorrectly suppress register writes.
  rex::graphics::PacketInfo bad{};
  REQUIRE_FALSE(PacketDisassembler::DisasmPacket(bytes.data(), &bad));
}

TEST_CASE("Register draw validates a wrapped reader without advancing the consumer",
          "[graphics][draw]") {
  const uint32_t body[] = {0x00012000, 0xCAFE, 0xBEEF, 0xC0012201, 0, 0x30084};
  std::array<uint8_t, 64> bytes{};
  for (size_t i = 0; i < std::size(body); ++i)
    for (unsigned b = 0; b < 4; ++b)
      bytes[(56 + i * 4 + b) % bytes.size()] = uint8_t(body[i] >> (24 - b * 8));
  rex::memory::RingBuffer ring(bytes.data(), bytes.size());
  ring.set_read_offset(56);
  ring.set_write_offset(16);
  struct Reader {
    rex::memory::RingBuffer ring;
    uint32_t Read() { return ring.ReadAndSwap<uint32_t>(); }
    void Skip(size_t count) { ring.AdvanceRead(count * 4); }
  };
  REQUIRE(draw::Validate(Reader{ring}, std::size(body)));
  REQUIRE(ring.read_offset() == 56);
  REQUIRE_FALSE(draw::Validate(Reader{ring}, std::size(body) - 1));
  REQUIRE(ring.read_offset() == 56);
}
