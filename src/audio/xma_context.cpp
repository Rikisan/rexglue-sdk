/**
******************************************************************************
* Xenia : Xbox 360 Emulator Research Project                                 *
******************************************************************************
* Copyright 2021 Ben Vanik. All rights reserved.                             *
* Released under the BSD license - see LICENSE in the root for more details. *
******************************************************************************
*
* @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
*/

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#include <rex/audio/xma/context.h>
#include <rex/audio/xma/decoder.h>
#include <rex/audio/xma/helpers.h>
#include <rex/dbg.h>
#include <rex/logging.h>
#include <rex/memory/ring_buffer.h>
#include <rex/platform.h>
#include <rex/stream.h>

extern "C" {
#if REX_COMPILER_MSVC
#pragma warning(push)
#pragma warning(disable : 4101 4244 5033)
#endif
#include "libavcodec/avcodec.h"
#include "libavutil/error.h"
#if REX_COMPILER_MSVC
#pragma warning(pop)
#endif
}  // extern "C"

// Credits for most of this code goes to:
// https://github.com/koolkdev/libertyv/blob/master/libav_wrapper/xma2dec.c

namespace rex::audio {

using stream::BitStream;

namespace {

// Guest physical memory; TranslatePhysical wraps every address into it.
constexpr uint32_t kPhysicalMemorySize = 0x20000000;

// Decode passes in a row a kick may spend with no output. Only output ends the
// loop in Work when frames are bad: an endless loop keeps jumping back to its
// start, and a packet header counting more frames than the packet chains sends
// the read offset back inside the packet. Frames in a good stream give output
// after a few passes; what a kick left is for the next one.
constexpr uint32_t kMaxPassesWithoutOutput = 1024;

// Input the decoder must not read. Each kind is logged the first time only: a
// stream that has one usually has it on every kick.
enum InputProblem : uint32_t {
  kInputNoAddress,
  kInputNoPackets,
  kInputPastPhysicalMemory,
  kInputReadOffsetPastEnd,
  kInputBadFrameSize,
};
std::atomic<uint32_t> input_problems_logged{0};

bool FirstInputProblem(InputProblem problem) {
  const uint32_t bit = 1u << problem;
  return !(input_problems_logged.fetch_or(bit, std::memory_order_relaxed) & bit);
}

// Whether input buffer `index` can be read: it has an address and packets, all
// of them in guest physical memory.
bool CheckInputBuffer(uint32_t context_id, const XMA_CONTEXT_DATA& data, uint8_t index) {
  const uint32_t address = data.GetInputBufferAddress(index);
  const uint32_t packets = data.GetInputBufferPacketCount(index);
  InputProblem problem;
  if (!address) {
    problem = kInputNoAddress;
  } else if (!packets) {
    problem = kInputNoPackets;
  } else if (uint64_t(address & (kPhysicalMemorySize - 1)) +
                 uint64_t(packets) * XmaContext::kBytesPerPacket >
             kPhysicalMemorySize) {
    problem = kInputPastPhysicalMemory;
  } else {
    return true;
  }
  if (FirstInputProblem(problem)) {
    REXAPU_WARN(
        "XmaContext {}: input buffer {} is marked valid but cannot be read (address {:08X}, "
        "{} packets) (logged once)",
        context_id, index, address, packets);
  }
  return false;
}

}  // namespace

const uint32_t XmaContext::kBitsPerPacketHeader;
const uint32_t XmaContext::kOutputMaxSizeBytes;

XmaContext::XmaContext()
    : work_completion_event_(rex::thread::Event::CreateAutoResetEvent(false)) {}

XmaContext::~XmaContext() {
  if (av_context_) {
    avcodec_free_context(&av_context_);
  }
  if (av_frame_) {
    av_frame_free(&av_frame_);
  }
  if (av_packet_) {
    // Its buffer wraps xma_frame_ with a free callback that does nothing.
    av_packet_free(&av_packet_);
  }
}

int XmaContext::Setup(uint32_t id, memory::Memory* memory, uint32_t guest_ptr) {
  id_ = id;
  memory_ = memory;
  guest_ptr_ = guest_ptr;

  // Allocate ffmpeg stuff. A packet's data is always xma_frame_ (PreparePacket),
  // so its buffer reference wraps that array: FFmpeg uses the frame in place and
  // the context owns no buffer of its own (it was an unused 128 KB allocation
  // for each of the 320 contexts; ReIGlue 0428).
  av_packet_ = av_packet_alloc();
  assert_not_null(av_packet_);
  // The size is an int before libavutil 57, a size_t after.
  av_packet_->buf = av_buffer_create(
      xma_frame_.data(), static_cast<int>(xma_frame_.size()), [](void*, uint8_t*) {}, nullptr, 0);

  // find the XMA2 audio decoder
  av_codec_ = avcodec_find_decoder(AV_CODEC_ID_XMAFRAMES);
  if (!av_codec_) {
    REXAPU_ERROR("XmaContext {}: Codec not found", id);
    return 1;
  }

  // The codec context, with the decoder's state (about 450 KB), is made by
  // PrepareDecoder on the context's first decode. A reset flushes and reuses
  // it; destruction releases it. Unused contexts still allocate no decoder.

  av_frame_ = av_frame_alloc();
  if (!av_frame_) {
    REXAPU_ERROR("XmaContext {}: Couldn't allocate frame", id);
    return 1;
  }

  // FYI: We're purposely not opening the codec here. That is done later.
  return 0;
}

bool XmaContext::Work() {
  if (!is_allocated() || !is_enabled()) {
    return false;
  }

  std::lock_guard<std::mutex> lock(lock_);
  // Again under the lock: Disable() (the guest's context lock, which then waits
  // in Block() only until the lock is free) or Release() may have run while
  // this thread waited for it. The context is the game's to rewrite after
  // either; decoding it anyway read it half-written and merged stale offsets
  // back over the game's.
  if (!is_allocated() || !is_enabled()) {
    return false;
  }
  set_is_enabled(false);

  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  XMA_CONTEXT_DATA data(context_ptr);
  const XMA_CONTEXT_DATA initial_data = data;

  if (!data.output_buffer_valid) {
    return true;
  }

  // The ring buffer's offsets are taken modulo its capacity.
  if (!data.output_buffer_block_count) {
    REXAPU_ERROR("XmaContext {}: Error - Received 0 for output_buffer_block_count!", id());
    return true;
  }

  memory::RingBuffer output_rb = PrepareOutputRingBuffer(&data);

  // A kick that brings no input means the stream has ended, so its final frame
  // comes out of the carry now. Flushing as soon as the input ran out instead
  // would cut into a stream that the title refills before its next kick.
  if (data.IsConsumeOnlyContext() || !data.IsAnyInputBufferValid()) {
    FlushCarry(&data);
  }

  // Consume-only context: no input, just drain remaining subframes.
  if (data.IsConsumeOnlyContext()) {
    if (current_frame_remaining_subframes_ == 0) {
      return true;
    }
    Consume(&output_rb, &data);
    data.output_buffer_write_offset = output_rb.write_offset() / kOutputBytesPerBlock;

    if (output_rb.empty()) {
      data.output_buffer_valid = 0;
    }
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  // Minimum free blocks needed before attempting a decode.
  // Use subframe_decode_count (clamped to 1) instead of full frame size.
  const uint32_t effective_sdc = std::max(static_cast<uint32_t>(1), data.subframe_decode_count);
  const int32_t minimum_subframe_decode_count =
      static_cast<int32_t>(effective_sdc) + data.output_buffer_padding;

  if (minimum_subframe_decode_count > remaining_subframe_blocks_in_output_buffer_) {
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  uint32_t passes_without_output = 0;
  while (remaining_subframe_blocks_in_output_buffer_ >= minimum_subframe_decode_count) {
    const uint32_t pre_decode_offset = data.input_buffer_read_offset;
    const uint8_t pre_remaining_subframes = current_frame_remaining_subframes_;
    const int32_t pre_remaining_blocks = remaining_subframe_blocks_in_output_buffer_;
    const uint32_t pre_buffer = data.current_buffer;

    Decode(&data);
    Consume(&output_rb, &data);

    // Don't abandon a partially consumed frame: Consume() hands over at most
    // subframe_decode_count blocks per pass, and nothing kicks the context
    // again to deliver the rest (xenia-canary 6bef1fbed).
    if ((!data.IsAnyInputBufferValid() || data.error_status == 4) &&
        current_frame_remaining_subframes_ == 0) {
      break;
    }

    // Decode didn't advance the read offset and produced no new frame, so no
    // progress is possible until the next buffer. Only checked when no
    // subframes were pending: with subframes left, Decode() skips on purpose
    // while Consume() drains the frame. A loop jump back to the frame it came
    // from leaves the offset where it was but wrote that frame: not a stall
    // (breaking made the rest wait for the next kick; xenia-edge 3ff76c969).
    if (pre_remaining_subframes == 0 && data.input_buffer_read_offset == pre_decode_offset &&
        current_frame_remaining_subframes_ == 0 &&
        remaining_subframe_blocks_in_output_buffer_ == pre_remaining_blocks &&
        data.current_buffer == pre_buffer) {
      REXAPU_NOISY_DEBUG("XmaContext {}: Decode stalled at offset {} (no progress)", id(),
                         pre_decode_offset);
      break;
    }

    if (remaining_subframe_blocks_in_output_buffer_ != pre_remaining_blocks) {
      passes_without_output = 0;
    } else if (++passes_without_output >= kMaxPassesWithoutOutput) {
      REXAPU_NOISY_DEBUG("XmaContext {}: No output after {} decode passes, stopping at offset {}",
                         id(), passes_without_output,
                         static_cast<uint32_t>(data.input_buffer_read_offset));
      break;
    }
  }

  const uint32_t new_write_offset = output_rb.write_offset() / kOutputBytesPerBlock;
  if (initial_data.IsAnyInputBufferValid() || new_write_offset != data.output_buffer_write_offset) {
    data.output_buffer_write_offset = new_write_offset;
  } else if (data.output_buffer_write_offset != data.output_buffer_read_offset) {
    // NFS: Carbon and NFS: Most Wanted use the write offset as a stall
    // detector, so it must equal the read offset while starved on input.
    // Not when this kick wrote something: FlushCarry() delivers a stream's
    // final frame exactly on a kick with no input.
    data.output_buffer_write_offset = data.output_buffer_read_offset;
    data.output_buffer_valid = 0;
  }

  // Signal the title that the output buffer is full.
  if (remaining_subframe_blocks_in_output_buffer_ == 0 && output_rb.empty()) {
    data.output_buffer_valid = 0;
  }

  StoreContextMerged(data, initial_data, context_ptr);
  return true;
}

void XmaContext::Enable() {
  std::lock_guard<std::mutex> lock(lock_);
  set_is_enabled(true);
}

bool XmaContext::Block(bool poll) {
  if (!lock_.try_lock()) {
    if (poll) {
      return false;
    }
    lock_.lock();
  }
  lock_.unlock();
  return true;
}

void XmaContext::Clear() {
  std::lock_guard<std::mutex> lock(lock_);
  REXAPU_NOISY_DEBUG("XmaContext: reset context {}", id());

  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  XMA_CONTEXT_DATA data(context_ptr);
  ClearLocked(&data);
  data.Store(context_ptr);
}

void XmaContext::ClearLocked(XMA_CONTEXT_DATA* data) {
  data->input_buffer_0_valid = 0;
  data->input_buffer_1_valid = 0;
  data->output_buffer_valid = 0;

  data->input_buffer_read_offset = kBitsPerPacketHeader;
  data->output_buffer_read_offset = 0;
  data->output_buffer_write_offset = 0;

  ResetDecoderState();
}

void XmaContext::ResetDecoderState() {
  // A freed or re-initialized context is a new logical stream, so the previous
  // wave's MDCT overlap-add tail must not survive into frame 0 of the next one.
  // Our FFmpeg registers wmapro_flush for xmaframes, clearing the overlap
  // without rebuilding MDCT/VLC tables every time a voice is recycled.
  // avcodec_flush_buffers only calls the codec's flush callback: an FFmpeg
  // without it for xmaframes (the fork's pinned commit; the line is
  // memory/thirdparty/0745-ffmpeg-xmaframes-flush.patch) keeps the old
  // overlap and bit stream state. Then the decoder is freed, as before 0745,
  // and PrepareDecoder makes a new one on the next decode.
  if (av_context_ && avcodec_is_open(av_context_) && av_codec_ && av_codec_->flush) {
    avcodec_flush_buffers(av_context_);
  } else if (av_context_) {
    static std::atomic<bool> logged_no_flush{false};
    if (avcodec_is_open(av_context_) && !logged_no_flush.exchange(true)) {
      REXAPU_INFO("XMA: FFmpeg's xmaframes decoder has no flush callback; a recycled "
                  "context reopens its decoder");
    }
    avcodec_free_context(&av_context_);
  }
  raw_frame_.fill(0);
  decoded_frame_.fill(0);
  carry_frame_.fill(0);
  carry_valid_ = false;
  pending_output_limit_ = 0;
  pending_start_skip_ = 0;
  current_frame_remaining_subframes_ = 0;
  loop_frame_output_limit_ = 0;
  loop_start_skip_pending_ = false;
}

void XmaContext::Disable() {
  std::lock_guard<std::mutex> lock(lock_);
  set_is_enabled(false);
}

void XmaContext::Release() {
  std::lock_guard<std::mutex> lock(lock_);
  assert_true(is_allocated());

  set_is_allocated(false);
  // A kick not yet worked must not carry over to the context's next allocation,
  // which the game sets up before kicking it.
  set_is_enabled(false);
  ResetDecoderState();
  auto context_ptr = memory()->TranslateVirtual(guest_ptr());
  std::memset(context_ptr, 0, sizeof(XMA_CONTEXT_DATA));
}

void XmaContext::SwapInputBuffer(XMA_CONTEXT_DATA* data) {
  if (data->current_buffer == 0) {
    data->input_buffer_0_valid = 0;
  } else {
    data->input_buffer_1_valid = 0;
  }
  data->current_buffer ^= 1;
  data->input_buffer_read_offset = kBitsPerPacketHeader;
}

void XmaContext::UpdateLoopStatus(XMA_CONTEXT_DATA* data) {
  if (data->loop_count == 0) {
    return;
  }

  const uint32_t loop_start = std::max(kBitsPerPacketHeader, data->loop_start);

  // A loop_end of 0 is never a frame's offset: a context with a loop count but
  // no loop plays through. Clamped to the header, it looped the first frame.
  if (data->input_buffer_read_offset != data->loop_end) {
    return;
  }

  data->input_buffer_read_offset = loop_start;
  loop_start_skip_pending_ = true;

  if (data->loop_count < 255) {
    data->loop_count--;
  }
}

int XmaContext::GetSampleRate(int id) {
  return kIdToSampleRate[std::min(id, 3)];
}

int16_t XmaContext::GetPacketNumber(size_t size, size_t bit_offset) {
  if (bit_offset < kBitsPerPacketHeader) {
    assert_always();
    return -1;
  }
  if (bit_offset >= (size << 3)) {
    assert_always();
    return -1;
  }
  size_t byte_offset = bit_offset >> 3;
  size_t packet_number = byte_offset / kBytesPerPacket;
  return static_cast<int16_t>(packet_number);
}

uint32_t XmaContext::GetCurrentInputBufferSize(XMA_CONTEXT_DATA* data) {
  return data->GetCurrentInputBufferPacketCount() * kBytesPerPacket;
}

uint8_t* XmaContext::GetCurrentInputBuffer(XMA_CONTEXT_DATA* data) {
  if (!CheckInputBuffer(id(), *data, data->current_buffer)) {
    return nullptr;
  }
  return memory()->TranslatePhysical(data->GetCurrentInputBufferAddress());
}

uint32_t XmaContext::GetAmountOfBitsToRead(uint32_t remaining_stream_bits, uint32_t frame_size) {
  return std::min(remaining_stream_bits, frame_size);
}

kPacketHandle XmaContext::GetPacketHandle(XMA_CONTEXT_DATA* data, uint32_t buffer_index,
                                          uint32_t packet_index,
                                          uint32_t current_input_packet_count) {
  kPacketHandle result{};
  const bool is_packet_in_next_buffer = packet_index >= current_input_packet_count;
  if (is_packet_in_next_buffer) {
    buffer_index ^= 1;
    packet_index -= current_input_packet_count;
  }

  if (!data->IsInputBufferValid(static_cast<uint8_t>(buffer_index))) {
    return result;
  }

  // A null address, no packets or packets past guest physical memory (logged
  // once there).
  if (!CheckInputBuffer(id(), *data, static_cast<uint8_t>(buffer_index))) {
    return result;
  }

  if (packet_index >= data->GetInputBufferPacketCount(static_cast<uint8_t>(buffer_index))) {
    REXAPU_ERROR("XmaContext {}: Packet expected in the {} buffer, but the buffer is too short!",
                 id(), is_packet_in_next_buffer ? "next" : "current");
    return result;
  }

  result.buffer_index_ = buffer_index;
  result.packet_index_ = packet_index;
  result.is_valid_ = true;
  return result;
}

const uint8_t* XmaContext::GetNextPacket(XMA_CONTEXT_DATA* data, uint32_t next_packet_index,
                                         uint32_t current_input_packet_count) {
  const kPacketHandle packet_handle =
      GetPacketHandle(data, data->current_buffer, next_packet_index, current_input_packet_count);
  if (!packet_handle.is_valid_) {
    return nullptr;
  }

  const uint32_t buffer_address =
      data->GetInputBufferAddress(static_cast<uint8_t>(packet_handle.buffer_index_));
  return memory()->TranslatePhysical(buffer_address) +
         packet_handle.packet_index_ * kBytesPerPacket;
}

uint32_t XmaContext::GetNextPacketReadOffset(uint8_t* buffer, uint32_t next_packet_index,
                                             uint32_t current_input_packet_count) {
  while (next_packet_index < current_input_packet_count) {
    uint8_t* next_packet = buffer + (next_packet_index * kBytesPerPacket);
    const uint32_t packet_frame_offset = xma::GetPacketFrameOffset(next_packet);

    if (packet_frame_offset <= kMaxFrameSizeinBits) {
      return (next_packet_index * kBitsPerPacket) + packet_frame_offset;
    }

    // No frame starts in this packet: it only continues a frame split across
    // the packet boundary. Follow its own skip count to the next packet of
    // the same sub-stream; the next packet in order may belong to another.
    const uint8_t next_skip = xma::GetPacketSkipCount(next_packet);
    if (next_skip == 0xFF) {
      break;
    }
    next_packet_index += next_skip + 1;
  }

  return kBitsPerPacketHeader;
}

uint32_t XmaContext::GetNextPacketReadOffset(XMA_CONTEXT_DATA* data, uint32_t next_packet_index,
                                             uint32_t current_input_packet_count) {
  const kPacketHandle packet_handle =
      GetPacketHandle(data, data->current_buffer, next_packet_index, current_input_packet_count);
  if (!packet_handle.is_valid_) {
    return kBitsPerPacketHeader;
  }

  const uint8_t buffer_index = static_cast<uint8_t>(packet_handle.buffer_index_);
  return GetNextPacketReadOffset(
      memory()->TranslatePhysical(data->GetInputBufferAddress(buffer_index)),
      packet_handle.packet_index_, data->GetInputBufferPacketCount(buffer_index));
}

memory::RingBuffer XmaContext::PrepareOutputRingBuffer(XMA_CONTEXT_DATA* data) {
  const uint32_t output_capacity = data->output_buffer_block_count * kOutputBytesPerBlock;
  const uint32_t output_read_offset = data->output_buffer_read_offset * kOutputBytesPerBlock;
  const uint32_t output_write_offset = data->output_buffer_write_offset * kOutputBytesPerBlock;

  if (output_capacity > kOutputMaxSizeBytes) {
    REXAPU_WARN(
        "XmaContext {}: Output buffer exceeds expected size! "
        "(Actual: {} Max: {})",
        id(), output_capacity, kOutputMaxSizeBytes);
  }

  uint8_t* output_buffer = memory()->TranslatePhysical(data->output_buffer_ptr);

  memory::RingBuffer output_rb(output_buffer, output_capacity);
  output_rb.set_read_offset(output_read_offset);
  output_rb.set_write_offset(output_write_offset);
  remaining_subframe_blocks_in_output_buffer_ =
      static_cast<int32_t>(output_rb.write_count()) / kOutputBytesPerBlock;

  return output_rb;
}

kPacketInfo XmaContext::GetPacketInfo(uint8_t* packet, uint32_t frame_offset) {
  kPacketInfo packet_info = {};
  packet_info.current_frame_offset_ = frame_offset;

  // With no frame start in the packet by its header, frames run from the read
  // offset (one follows a frame that ended on the previous packet's last bit).
  uint32_t first_frame_offset = xma::GetPacketFrameOffset(packet);
  if (first_frame_offset >= kBitsPerPacket) {
    first_frame_offset = frame_offset;
  }
  BitStream stream(packet, kBitsPerPacket);
  stream.SetOffset(first_frame_offset);

  // Report the first frame starting at or after frame_offset.
  bool resolved = false;
  auto consider_frame = [&](uint32_t offset, uint32_t size) {
    if (!resolved && offset >= frame_offset) {
      resolved = true;
      packet_info.current_frame_offset_ = offset;
    }
    if (offset != frame_offset) {
      return;
    }
    packet_info.current_frame_ = packet_info.frame_count_;
    packet_info.current_frame_size_ = size;
  };

  if (frame_offset < first_frame_offset) {
    packet_info.current_frame_ = 0;
    packet_info.current_frame_size_ = first_frame_offset - frame_offset;
    resolved = true;
  }

  while (true) {
    if (stream.BitsRemaining() < kBitsPerFrameHeader) {
      // This frame's 15-bit header runs into the next packet, so its size
      // isn't readable yet. Count it anyway, or the caller takes the previous
      // frame for the packet's last and skips straight past this one. Size 0
      // sends it to the split-header path.
      if (stream.BitsRemaining() > 0) {
        consider_frame(static_cast<uint32_t>(stream.offset_bits()), 0);
        packet_info.frame_count_++;
      }
      break;
    }

    const uint64_t frame_size = stream.Peek(kBitsPerFrameHeader);
    if (frame_size == 0 || frame_size == xma::kMaxFrameLength) {
      break;
    }

    consider_frame(static_cast<uint32_t>(stream.offset_bits()), static_cast<uint32_t>(frame_size));

    packet_info.frame_count_++;

    if (frame_size > stream.BitsRemaining()) {
      break;
    }

    stream.Advance(frame_size - 1);

    if (stream.Read(1) == 0) {
      break;
    }
  }

  if (xma::IsPacketXma2Type(packet)) {
    const uint8_t xma2_frame_count = xma::GetPacketFrameCount(packet);
    if (xma2_frame_count > packet_info.frame_count_) {
      if (packet_info.current_frame_size_ == 0) {
        packet_info.current_frame_ = packet_info.frame_count_;
      }
      packet_info.frame_count_ = xma2_frame_count;
    }
  }
  return packet_info;
}

void XmaContext::StoreContextMerged(const XMA_CONTEXT_DATA& data,
                                    const XMA_CONTEXT_DATA& initial_data, uint8_t* context_ptr) {
  XMA_CONTEXT_DATA fresh(context_ptr);

  fresh.loop_count = data.loop_count;
  fresh.output_buffer_write_offset = data.output_buffer_write_offset;
  if (initial_data.input_buffer_0_valid && !data.input_buffer_0_valid) {
    fresh.input_buffer_0_valid = 0;
  }
  if (initial_data.input_buffer_1_valid && !data.input_buffer_1_valid) {
    fresh.input_buffer_1_valid = 0;
  }

  if (initial_data.output_buffer_valid && !data.output_buffer_valid) {
    fresh.output_buffer_valid = 0;
  }

  fresh.input_buffer_read_offset = data.input_buffer_read_offset;
  fresh.error_status = data.error_status;
  fresh.current_buffer = data.current_buffer;
  // The output read offset is the title's: the decoder only reads it, so the
  // value from before this pass would undo an advance the title made meanwhile
  // (upstream rexglue 7e3ecfa5). Clear() resets it with a plain Store.

  fresh.Store(context_ptr);
}

void XmaContext::Consume(memory::RingBuffer* output_rb, const XMA_CONTEXT_DATA* data) {
  if (!current_frame_remaining_subframes_) {
    return;
  }

  if (loop_frame_output_limit_ > 0) {
    const uint8_t total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock)
                                    << data->is_stereo;
    const uint8_t consumed = total_subframes - current_frame_remaining_subframes_;
    if (consumed >= loop_frame_output_limit_) {
      remaining_subframe_blocks_in_output_buffer_ -= data->output_buffer_padding;
      current_frame_remaining_subframes_ = 0;
      loop_frame_output_limit_ = 0;
      return;
    }
  }

  const uint8_t effective_sdc = std::max(static_cast<uint32_t>(1), data->subframe_decode_count);
  int8_t subframes_to_write = std::min(static_cast<int8_t>(current_frame_remaining_subframes_),
                                       static_cast<int8_t>(effective_sdc));

  if (loop_frame_output_limit_ > 0) {
    const uint8_t total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock)
                                    << data->is_stereo;
    const uint8_t consumed = total_subframes - current_frame_remaining_subframes_;
    const int8_t remaining_until_limit = static_cast<int8_t>(loop_frame_output_limit_ - consumed);
    if (subframes_to_write > remaining_until_limit) {
      subframes_to_write = remaining_until_limit;
    }
  }

  const int8_t raw_frame_read_offset =
      ((kBytesPerFrameChannel / kOutputBytesPerBlock) << data->is_stereo) -
      current_frame_remaining_subframes_;

  output_rb->Write(raw_frame_.data() + (kOutputBytesPerBlock * raw_frame_read_offset),
                   subframes_to_write * kOutputBytesPerBlock);

  const int8_t headroom = (current_frame_remaining_subframes_ - subframes_to_write == 0)
                              ? data->output_buffer_padding
                              : 0;

  remaining_subframe_blocks_in_output_buffer_ -= subframes_to_write + headroom;
  current_frame_remaining_subframes_ -= subframes_to_write;
}

int XmaContext::PrepareDecoder(int sample_rate, bool is_two_channel) {
  sample_rate = GetSampleRate(sample_rate);

  uint32_t channels = is_two_channel ? 2 : 1;
  if (!av_context_ || av_context_->sample_rate != sample_rate ||
      av_context_->channels != static_cast<int>(channels)) {
    REXAPU_NOISY_DEBUG("XmaContext {}: Codec reinit: rate {} -> {}, channels {} -> {}", id(),
                       av_context_ ? av_context_->sample_rate : 0, sample_rate,
                       av_context_ ? av_context_->channels : 0, channels);
    if (av_context_) {
      avcodec_free_context(&av_context_);
    }
    av_context_ = avcodec_alloc_context3(av_codec_);
    if (!av_context_) {
      REXAPU_ERROR("XmaContext {}: Couldn't allocate context", id());
      return -1;
    }

    av_context_->sample_rate = sample_rate;
    av_context_->channels = channels;
    av_context_->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;

    if (avcodec_open2(av_context_, av_codec_, NULL) < 0) {
      REXAPU_ERROR("XmaContext: Failed to reopen FFmpeg context");
      // Freed, so the next decode tries to open it again instead of using an
      // unopened context whose format already matches.
      avcodec_free_context(&av_context_);
      return -1;
    }
    return 1;
  }
  return 0;
}

void XmaContext::PreparePacket(uint32_t frame_size, uint32_t frame_padding) {
  av_packet_->data = xma_frame_.data();
  av_packet_->size = static_cast<int>(1 + ((frame_padding + frame_size) / 8) +
                                      (((frame_padding + frame_size) % 8) ? 1 : 0));

  auto padding_end = av_packet_->size * 8 - (8 + frame_padding + frame_size);
  assert_true(padding_end < 8);
  xma_frame_[0] = ((frame_padding & 7) << 5) | ((padding_end & 7) << 2);
}

bool XmaContext::DecodePacket(AVCodecContext* av_context, const AVPacket* av_packet,
                              AVFrame* av_frame) {
  if (!av_context) {
    return false;  // PrepareDecoder could not make it.
  }
  auto ret = avcodec_send_packet(av_context, av_packet);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_ERROR("XmaContext {}: Error sending packet for decoding: {} ({})", id(), errbuf, ret);
    return false;
  }
  ret = avcodec_receive_frame(av_context, av_frame);

  if (ret == AVERROR(EAGAIN)) {
    return false;
  }
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_ERROR("XmaContext {}: Error during decoding: {} ({})", id(), errbuf, ret);
    return false;
  }
  return true;
}

// Makes the carried frame current, completed with `head` (the first
// kDecoderStartPadding samples of the next decode), or with silence if null.
void XmaContext::EmitCarry(const XMA_CONTEXT_DATA* data, const uint8_t* head) {
  const size_t pad_bytes = kDecoderStartPadding * kBytesPerSample << data->is_stereo;
  const size_t carry_bytes = (kBytesPerFrameChannel << data->is_stereo) - pad_bytes;
  std::memcpy(raw_frame_.data(), carry_frame_.data(), carry_bytes);
  if (head) {
    std::memcpy(raw_frame_.data() + carry_bytes, head, pad_bytes);
  } else {
    std::memset(raw_frame_.data() + carry_bytes, 0, pad_bytes);
  }

  current_frame_remaining_subframes_ = 4 << data->is_stereo;
  loop_frame_output_limit_ = pending_output_limit_;
  current_frame_remaining_subframes_ -=
      std::min(pending_start_skip_, current_frame_remaining_subframes_);
}

// The realignment in Decode emits each frame one decode late, so the stream's
// final frame is still sitting in the carry when the input runs out. Without
// this every stream comes up one frame (512 samples) short, and a voice that
// waits for its full sample count never finishes: the title keeps kicking it
// and the voice is never freed for another sound.
void XmaContext::FlushCarry(const XMA_CONTEXT_DATA* data) {
  if (!carry_valid_ || current_frame_remaining_subframes_ > 0) {
    return;
  }
  EmitCarry(data, nullptr);

  // If more input arrives later, its first decode re-primes the carry and
  // drops the head that the silence above stood in for, so the alignment holds.
  carry_valid_ = false;
  pending_output_limit_ = 0;
  pending_start_skip_ = 0;
}

void XmaContext::Decode(XMA_CONTEXT_DATA* data) {
  SCOPE_profile_cpu_f("apu");

  if (!data->IsAnyInputBufferValid()) {
    return;
  }

  if (current_frame_remaining_subframes_ > 0) {
    return;
  }

  if (!data->IsCurrentInputBufferValid()) {
    SwapInputBuffer(data);
    if (!data->IsCurrentInputBufferValid()) {
      return;
    }
  }

  uint8_t* current_input_buffer = GetCurrentInputBuffer(data);
  if (!current_input_buffer) {
    // Nothing in it the decoder can read: consumed, and the other buffer is next.
    SwapInputBuffer(data);
    return;
  }

  input_buffer_.fill(0);

  // Loop-end frame: decode it here (output limited to loop_subframe_end),
  // jump to loop_start afterwards in the next-offset step.
  bool is_loop_end_frame = false;
  if (data->loop_count > 0) {
    is_loop_end_frame = (data->input_buffer_read_offset == data->loop_end);
  }

  if (data->input_buffer_read_offset < kBitsPerPacketHeader) {
    data->input_buffer_read_offset = kBitsPerPacketHeader;
  }

  const uint32_t current_input_size = GetCurrentInputBufferSize(data);
  const uint32_t current_input_packet_count = current_input_size / kBytesPerPacket;

  if (data->input_buffer_read_offset >= current_input_size * 8) {
    // Past the buffer's last packet: nothing is left to read in it.
    if (FirstInputProblem(kInputReadOffsetPastEnd)) {
      REXAPU_WARN(
          "XmaContext {}: input read offset {} is past the end of buffer {} ({} packets); "
          "dropped as consumed (logged once)",
          id(), static_cast<uint32_t>(data->input_buffer_read_offset),
          static_cast<uint32_t>(data->current_buffer), current_input_packet_count);
    }
    SwapInputBuffer(data);
    return;
  }

  const int16_t packet_index = GetPacketNumber(current_input_size, data->input_buffer_read_offset);

  if (packet_index == -1) {
    REXAPU_ERROR("XmaContext {}: Invalid packet index. Input read offset: {}", id(),
                 static_cast<uint32_t>(data->input_buffer_read_offset));
    return;
  }

  uint8_t* packet = current_input_buffer + (packet_index * kBytesPerPacket);
  const uint32_t packet_first_frame_offset = xma::GetPacketFrameOffset(packet);
  uint32_t relative_offset = data->input_buffer_read_offset % kBitsPerPacket;

  // Before the packet's first frame is the tail of a frame from the previous
  // packet. A header without a frame start in the packet doesn't mark one.
  if (packet_first_frame_offset < kBitsPerPacket && relative_offset < packet_first_frame_offset) {
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + packet_first_frame_offset;
    relative_offset = packet_first_frame_offset;
  }

  const uint8_t skip_count = xma::GetPacketSkipCount(packet);

  // Full packet skip (0xFF) -- no new frames begin in this packet.
  if (skip_count == 0xFF) {
    const uint32_t next_packet_index_skip = packet_index + 1;
    uint32_t next_input_offset =
        GetNextPacketReadOffset(data, next_packet_index_skip, current_input_packet_count);
    if (next_packet_index_skip >= current_input_packet_count ||
        next_input_offset == kBitsPerPacketHeader) {
      SwapInputBuffer(data);
    }
    data->input_buffer_read_offset = next_input_offset;
    return;
  }

  kPacketInfo packet_info = GetPacketInfo(packet, relative_offset);

  // Titles can write loop_start one bit short of the frame boundary. Read from
  // there, the frame looks like a split header and resolves to a garbage size;
  // FFmpeg rejects it and the context stays silent for the rest of the session.
  if (loop_start_skip_pending_ && packet_info.current_frame_offset_ != relative_offset) {
    REXAPU_NOISY_DEBUG(
        "XmaContext {}: loop_start {} is not a frame boundary in packet {}, resolving to {}", id(),
        relative_offset, packet_index, packet_info.current_frame_offset_);
    relative_offset = packet_info.current_frame_offset_;
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + relative_offset;
    packet_info = GetPacketInfo(packet, relative_offset);
  }

  const uint32_t packet_to_skip = skip_count + 1;
  const uint32_t next_packet_index = packet_index + packet_to_skip;

  // Frame header split across packet boundary.
  if (packet_info.current_frame_size_ == 0) {
    const uint8_t* next_packet = GetNextPacket(data, next_packet_index, current_input_packet_count);
    if (!next_packet) {
      SwapInputBuffer(data);
      return;
    }
    std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);
    std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                kBytesPerPacketData);

    BitStream combined(input_buffer_.data(), (kBitsPerPacket - kBitsPerPacketHeader) * 2);
    combined.SetOffset(relative_offset - kBitsPerPacketHeader);

    uint64_t frame_size = combined.Peek(kBitsPerFrameHeader);
    if (frame_size == xma::kMaxFrameLength) {
      data->error_status = 4;
      return;
    }
    packet_info.current_frame_size_ = static_cast<uint32_t>(frame_size);
  }

  // A frame starts in this packet, is at least its 15-bit header long and lies
  // in the two packets copied below. Anything else means the read offset is not
  // at a frame or the data is not XMA (a size under 8 bits made BitStream::Copy
  // hand memcpy about 2^61 bytes). Decoding picks up again at the first frame
  // of the next packet.
  const bool frame_in_reach =
      relative_offset >= kBitsPerPacketHeader && relative_offset < kBitsPerPacket &&
      packet_info.current_frame_size_ >= kBitsPerFrameHeader &&
      packet_info.current_frame_size_ <=
          (kBitsPerPacket - kBitsPerPacketHeader) * 2 - (relative_offset - kBitsPerPacketHeader);
  if (!frame_in_reach) {
    if (FirstInputProblem(kInputBadFrameSize)) {
      REXAPU_WARN(
          "XmaContext {}: frame size {} bits at input read offset {} (packet {} of {}) is not "
          "a frame; skipped to the next packet (logged once)",
          id(), packet_info.current_frame_size_,
          static_cast<uint32_t>(data->input_buffer_read_offset), packet_index,
          current_input_packet_count);
    }
    const uint32_t next_packet_index_skip = packet_index + 1;
    const uint32_t next_input_offset =
        GetNextPacketReadOffset(data, next_packet_index_skip, current_input_packet_count);
    if (next_packet_index_skip >= current_input_packet_count ||
        next_input_offset == kBitsPerPacketHeader) {
      SwapInputBuffer(data);
    }
    data->input_buffer_read_offset = next_input_offset;
    // Frames were dropped, so the carried tail no longer adjoins the next block.
    carry_valid_ = false;
    return;
  }

  BitStream stream(current_input_buffer, (packet_index + 1) * kBitsPerPacket);
  stream.SetOffset(data->input_buffer_read_offset);

  const uint64_t bits_to_copy = GetAmountOfBitsToRead(static_cast<uint32_t>(stream.BitsRemaining()),
                                                      packet_info.current_frame_size_);

  if (bits_to_copy == 0) {
    REXAPU_ERROR("XmaContext {}: There are no bits to copy!", id());
    SwapInputBuffer(data);
    return;
  }

  if (packet_info.isLastFrameInPacket()) {
    if (stream.BitsRemaining() < packet_info.current_frame_size_) {
      const uint8_t* next_packet =
          GetNextPacket(data, next_packet_index, current_input_packet_count);
      if (!next_packet) {
        data->error_status = 4;
        return;
      }
      std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                  kBytesPerPacketData);
    }
  }

  std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);

  stream = BitStream(input_buffer_.data(), (kBitsPerPacket - kBitsPerPacketHeader) * 2);
  stream.SetOffset(relative_offset - kBitsPerPacketHeader);

  xma_frame_.fill(0);

  const uint32_t padding_start =
      static_cast<uint8_t>(stream.Copy(xma_frame_.data() + 1, packet_info.current_frame_size_));

  decoded_frame_.fill(0);

  if (PrepareDecoder(data->sample_rate, bool(data->is_stereo)) == 1) {
    // Reopening the codec restarts its output; the carried tail belongs to the
    // old stream.
    carry_valid_ = false;
  }
  PreparePacket(packet_info.current_frame_size_, padding_start);
  const bool decoded = DecodePacket(av_context_, av_packet_, av_frame_);
  if (decoded) {
    ConvertFrame(reinterpret_cast<const uint8_t**>(&av_frame_->data), bool(data->is_stereo),
                 decoded_frame_.data());

    // Realign the decoder's output onto the bitstream's sample numbering: the
    // samples of the frame just decoded run from kDecoderStartPadding into this
    // block and finish in the head of the next one.
    const size_t pad_bytes = kDecoderStartPadding * kBytesPerSample << data->is_stereo;
    const size_t carry_bytes = (kBytesPerFrameChannel << data->is_stereo) - pad_bytes;

    // Loop end: limit output to subframes 0..loop_subframe_end.
    const uint8_t decoded_output_limit =
        is_loop_end_frame ? static_cast<uint8_t>((data->loop_subframe_end + 1) << data->is_stereo)
                          : 0;
    // Loop start: skip leading subframes per loop_subframe_skip. skip == 4
    // means the whole frame is a warm-up frame (frame-aligned loop start):
    // decode seeds the codec state, output is fully discarded.
    const uint8_t decoded_start_skip =
        loop_start_skip_pending_ ? static_cast<uint8_t>(data->loop_subframe_skip << data->is_stereo)
                                 : 0;
    loop_start_skip_pending_ = false;

    if (carry_valid_) {
      EmitCarry(data, decoded_frame_.data());
    }

    std::memcpy(carry_frame_.data(), decoded_frame_.data() + pad_bytes, carry_bytes);
    carry_valid_ = true;
    pending_output_limit_ = decoded_output_limit;
    pending_start_skip_ = decoded_start_skip;
  } else {
    // A dropped frame breaks the carry's adjacency; re-prime rather than splice
    // two blocks that are not neighbors.
    carry_valid_ = false;
  }

  // Compute where to go next.
  if (is_loop_end_frame) {
    UpdateLoopStatus(data);
    return;
  }

  if (!packet_info.isLastFrameInPacket()) {
    const uint32_t next_frame_offset =
        (data->input_buffer_read_offset + bits_to_copy) % kBitsPerPacket;
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + next_frame_offset;
    return;
  }

  // A frame that ended on its packet's last bit is followed right after the
  // next packet's header, whatever that header says: EA's XMA1 headers say no
  // frame starts there, and following them dropped the frame (xenia-edge
  // 0ce969b9e).
  if (packet_info.current_frame_size_ == kBitsPerPacket - relative_offset) {
    const kPacketHandle next_handle =
        GetPacketHandle(data, data->current_buffer, next_packet_index, current_input_packet_count);
    if (next_handle.is_valid_) {
      if (next_packet_index >= current_input_packet_count) {
        SwapInputBuffer(data);
      }
      data->input_buffer_read_offset =
          next_handle.packet_index_ * kBitsPerPacket + kBitsPerPacketHeader;
      return;
    }
  }

  // The next packet may sit in the next input buffer: continue there at the
  // packet the skip count points to, not at that buffer's first packet.
  uint32_t next_input_offset =
      GetNextPacketReadOffset(data, next_packet_index, current_input_packet_count);

  if (next_packet_index >= current_input_packet_count ||
      next_input_offset == kBitsPerPacketHeader) {
    SwapInputBuffer(data);
  }

  if (next_input_offset == kBitsPerPacketHeader) {
    // One the decoder cannot read is dropped by the next Decode().
    const uint8_t* next_buffer =
        data->IsAnyInputBufferValid() ? GetCurrentInputBuffer(data) : nullptr;
    if (next_buffer) {
      next_input_offset = xma::GetPacketFrameOffset(next_buffer);

      if (next_input_offset > kMaxFrameSizeinBits) {
        SwapInputBuffer(data);
        return;
      }
    }
  }
  data->input_buffer_read_offset = next_input_offset;
}

void XmaContext::ConvertFrame(const uint8_t** samples, bool is_two_channel,
                              uint8_t* output_buffer) {
  // Loop through every sample, convert and drop it into the output array.
  // If more than one channel, we need to interleave the samples from each
  // channel next to each other. Always saturate because FFmpeg output is
  // not limited to [-1, 1] (for example 1.095 as seen in 5454082B).
  constexpr float scale = (1 << 15) - 1;
  auto out = reinterpret_cast<int16_t*>(output_buffer);

  // For testing of vectorized versions, stereo audio is common in 4D5307E6,
  // since the first menu frame; the intro cutscene also has more than 2
  // channels.
#if REX_ARCH_AMD64
  static_assert(kSamplesPerFrame % 8 == 0);
  const auto in_channel_0 = reinterpret_cast<const float*>(samples[0]);
  const __m128 scale_mm = _mm_set1_ps(scale);
  if (is_two_channel) {
    const auto in_channel_1 = reinterpret_cast<const float*>(samples[1]);
    const __m128i shufmask = _mm_set_epi8(14, 15, 6, 7, 12, 13, 4, 5, 10, 11, 2, 3, 8, 9, 0, 1);
    for (uint32_t i = 0; i < kSamplesPerFrame; i += 4) {
      // Load 8 samples, 4 for each channel.
      __m128 in_mm0 = _mm_loadu_ps(&in_channel_0[i]);
      __m128 in_mm1 = _mm_loadu_ps(&in_channel_1[i]);
      // Rescale.
      in_mm0 = _mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = _mm_mul_ps(in_mm1, scale_mm);
      // Cast to int32.
      __m128i out_mm0 = _mm_cvtps_epi32(in_mm0);
      __m128i out_mm1 = _mm_cvtps_epi32(in_mm1);
      // Saturated cast and pack to int16.
      __m128i out_mm = _mm_packs_epi32(out_mm0, out_mm1);
      // Interleave channels and byte swap.
      out_mm = _mm_shuffle_epi8(out_mm, shufmask);
      // Store, as [out + i * 4] movdqu.
      _mm_storeu_si128(reinterpret_cast<__m128i*>(&out[i * 2]), out_mm);
    }
  } else {
    const __m128i shufmask = _mm_set_epi8(14, 15, 12, 13, 10, 11, 8, 9, 6, 7, 4, 5, 2, 3, 0, 1);
    for (uint32_t i = 0; i < kSamplesPerFrame; i += 8) {
      // Load 8 samples, as [in_channel_0 + i * 4] and
      // [in_channel_0 + i * 4 + 16] movups.
      __m128 in_mm0 = _mm_loadu_ps(&in_channel_0[i]);
      __m128 in_mm1 = _mm_loadu_ps(&in_channel_0[i + 4]);
      // Rescale.
      in_mm0 = _mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = _mm_mul_ps(in_mm1, scale_mm);
      // Cast to int32.
      __m128i out_mm0 = _mm_cvtps_epi32(in_mm0);
      __m128i out_mm1 = _mm_cvtps_epi32(in_mm1);
      // Saturated cast and pack to int16.
      __m128i out_mm = _mm_packs_epi32(out_mm0, out_mm1);
      // Byte swap.
      out_mm = _mm_shuffle_epi8(out_mm, shufmask);
      // Store, as [out + i * 2] movdqu.
      _mm_storeu_si128(reinterpret_cast<__m128i*>(&out[i]), out_mm);
    }
  }
#else
  uint32_t o = 0;
  for (uint32_t i = 0; i < kSamplesPerFrame; i++) {
    for (uint32_t j = 0; j <= uint32_t(is_two_channel); j++) {
      // Select the appropriate array based on the current channel.
      auto in = reinterpret_cast<const float*>(samples[j]);

      // Raw samples sometimes aren't within [-1, 1]
      float scaled_sample = rex::clamp_float(in[i], -1.0f, 1.0f) * scale;

      // Round the sample (as cvtps_epi32 in the SSE path does) and output it
      // in big endian.
      auto sample = static_cast<int16_t>(std::lrintf(scaled_sample));
      out[o++] = rex::byte_swap(sample);
    }
  }
#endif
}

}  // namespace rex::audio
