/**
 * @file        graphics/register_draw.cpp
 * @brief       Ordered register/draw batches: the command processor consumer
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// Ordered generic producer batches; all backend behavior stays in the central
// register and draw handlers, including texture dirtiness, VIZ and frame stats.
#include <rex/graphics/command_processor.h>
#include <rex/graphics/register_draw.h>
#include <rex/logging.h>

namespace rex::graphics {
static_assert(draw::kRegisterCount == RegisterFile::kRegisterCount);
namespace {
struct BatchReader {
  memory::RingBuffer reader;
  uint32_t Read() { return reader.ReadAndSwap<uint32_t>(); }
  void Skip(size_t words) { reader.AdvanceRead(words * sizeof(uint32_t)); }
};
}  // namespace

bool CommandProcessor::ExecuteRegisterDraw(memory::RingBuffer* reader, uint32_t packet,
                                           uint32_t count) {
  // These counters have one writer (the CP thread); use relaxed load/store,
  // not a locked read-modify-write on every batch. Other threads only query.
  register_draw_consumed_.store(register_draw_consumed_.load(std::memory_order_relaxed) + 1,
                                std::memory_order_relaxed);
  // Check EVERYTHING before applying state. Payload stays in the ring until
  // consumed, so no frame-count retention rule or asynchronous host ownership.
  auto probe = *reader;
  const bool valid = !(packet & 1) && GetRegisterDrawProtocolVersion() == draw::kVersion &&
                     count >= 2 && count <= draw::kMaxWords + 1 &&
                     probe.ReadAndSwap<uint32_t>() == draw::kVersion &&
                     draw::Validate(BatchReader{probe}, count - 1);
  if (!valid) {
    register_draw_rejected_.store(register_draw_rejected_.load(std::memory_order_relaxed) + 1,
                                  std::memory_order_relaxed);
    REXLOG_ERROR("Register draw: malformed or unsupported ordered batch ({} words)", count);
    reader->AdvanceRead(count * sizeof(uint32_t));
    return false;  // A corrupt replacement must never silently discard a draw.
  }
  reader->AdvanceRead(sizeof(uint32_t));  // Version.
  uint32_t remaining = count - 1;
  while (remaining) {
    const uint32_t header = reader->ReadAndSwap<uint32_t>();
    --remaining;
    if (header == 0x80000000u)
      continue;
    const uint32_t words = ((header >> 16) & 0x3FFF) + 1;
    if ((header >> 30) == 0) {
      // Reuse the range path (constant blocks, binding dirtiness, tracing).
      ExecutePacketType0(reader, header);
      remaining -= words;
      continue;
    }
    current_packet_predicated_ = (header & 1) != 0;
    bool result = true;
    if (current_packet_predicated_ && !(bin_select_ & bin_mask_)) {
      reader->AdvanceRead(words * sizeof(uint32_t));
    } else {
      result = ExecutePacketType3_DRAW_INDX(reader, header, words);
    }
    register_draw_completed_.store(register_draw_completed_.load(std::memory_order_relaxed) + 1,
                                   std::memory_order_relaxed);
    return result;
  }
  return false;  // Validation requires a final draw.
}
}  // namespace rex::graphics
