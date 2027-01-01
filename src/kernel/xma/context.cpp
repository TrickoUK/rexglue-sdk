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

/*
 * Derived from https://github.com/koolkdev/libertyv/blob/master/libav_wrapper/xma2dec.c
 */

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

#include "kernel/xma/context.h"
#include "base/env_switch.h"
#include "apu/wav_writer.h"
#include "kernel/xma/decoder.h"
#include "kernel/xma/packet.h"
#include <rex/platform/perf.h>
#include <rex/logging/log_category.h>
#include <rex/platform.h>
#include <rex/memory/stream.h>
#include <rex/platform/sync.h>

#include <simde/x86/ssse3.h>

extern "C" {
#include "libavcodec/avcodec.h"
#include "libavutil/error.h"
}  // extern "C"

namespace rex::kernel {

const u32 XMAContext::kBitsPerPacketHeader;
const u32 XMAContext::kOutputMaxSizeBytes;

namespace {

/** Streams apu.dump_dir has written, over every context. */
std::atomic<u32> g_dumped_streams{0};

}  // namespace

const XMAOptions& XMAContext::Options() const {
  static const XMAOptions kDefaults;
  return options_ ? *options_ : kDefaults;
}

XMAContext::XMAContext()
    : work_completion_event_(rex::platform::Event::CreateAutoResetEvent(false)) {}

XMAContext::~XMAContext() {
  if (av_packet_) {
    av_packet_free(&av_packet_);
  }
  if (av_context_) {
    avcodec_free_context(&av_context_);
  }
  if (av_frame_) {
    av_frame_free(&av_frame_);
  }
}

int XMAContext::Setup(u32 id, kernel::GuestAddressSpace* memory, u32 guest_ptr) {
  id_ = id;
  memory_ = memory;
  guest_ptr_ = guest_ptr;

  av_packet_ = av_packet_alloc();
  REX_ASSERT(av_packet_ != nullptr);
  av_packet_->buf = av_buffer_alloc(128 * 1024);

  av_codec_ = avcodec_find_decoder(AV_CODEC_ID_XMAFRAMES);
  if (!av_codec_) {
    REXAPU_FAIL(1, "XMAContext {}: Codec not found", id);
  }

  // An FFmpeg decoder takes about half a megabyte, so a context has one only while a stream uses it.
  // With REX_XMA_LAZY_DECODER=0 every context gets one here and keeps one (kill switch).
  keeps_decoder_ = !ReadEnvSwitch("REX_XMA_LAZY_DECODER");
  if (keeps_decoder_) {
    av_context_ = avcodec_alloc_context3(av_codec_);
    if (!av_context_) {
      REXAPU_FAIL(1, "XMAContext {}: Couldn't allocate context", id);
    }

    av_context_->channels = 0;
    av_context_->sample_rate = 0;
  }

  av_frame_ = av_frame_alloc();
  if (!av_frame_) {
    REXAPU_FAIL(1, "XMAContext {}: Couldn't allocate frame", id);
  }

  return 0;
}

bool XMAContext::Work() {
  if (!IsAllocated() || !IsEnabled()) {
    return false;
  }

  std::lock_guard<std::mutex> lock(lock_);
  SetEnabled(false);

  auto context_ptr = GetAddressSpace()->TranslateVirtual(GetGuestPtr());
  XMA_CONTEXT_DATA data(context_ptr);
  const XMA_CONTEXT_DATA initial_data = data;

  ++stats_.kicks;
  stats_.sample_rate = static_cast<u32>(GetSampleRate(data.sample_rate));
  stats_.channels = 1u + data.is_stereo;
  stats_.subframe_decode_count = data.subframe_decode_count;
  stats_.output_padding = data.output_buffer_padding;
  stats_.output_blocks = data.output_buffer_block_count;
  stats_.loop_count = data.loop_count;
  LogEvent("kick");

  if (!data.output_buffer_valid) {
    return true;
  }

  // With REX_XMA_OUTPUT_BOUNDS=0 the ring copies outside the buffer (kill switch).
  static const bool kChecksOffsets = ReadEnvSwitch("REX_XMA_OUTPUT_BOUNDS");
  if (kChecksOffsets && (data.output_buffer_write_offset > data.output_buffer_block_count ||
                         data.output_buffer_read_offset > data.output_buffer_block_count)) {
    // The title set this up wrong, so nothing is written.
    if (++stats_.refused_kicks == 1) {
      REXAPU_ERROR("XMAContext {}: output offsets {} (write) and {} (read) are outside {} blocks, "
                   "later ones are only counted",
                   GetID(), u32{data.output_buffer_write_offset},
                   u32{data.output_buffer_read_offset}, u32{data.output_buffer_block_count});
    }
    return true;
  }

  memory::RingBuffer output_rb = PrepareOutputRingBuffer(&data);

  // A kick without input is the title asking for what is left. A kick that only runs out of input is
  // not: a stream fed one buffer at a time would get a gap after each.
  const bool no_more_input = !data.IsAnyInputBufferValid();
  // The title has had the first part of the held frame and brings nothing: the stream is over.
  finishes_held_frame_ =
      no_more_input && carry_output_ != 0 && current_frame_remaining_subframes_ == 0;

  if (data.IsConsumeOnlyContext()) {
    if (current_frame_remaining_subframes_ == 0 && !(no_more_input && ReleaseHeldFrame())) {
      return true;
    }
    const i32 cut = loop_frame_output_limit_ != 0
                        ? (4 << raw_frame_is_stereo_) - i32{loop_frame_output_limit_}
                        : 0;
    const i32 blocks = std::min(i32{current_frame_remaining_subframes_} - cut,
                                std::max(1, static_cast<i32>(data.subframe_decode_count)));
    if (blocks > remaining_subframe_blocks_in_output_buffer_) {
      return true;
    }
    const bool wrote = Consume(&output_rb, &data) > 0;
    data.output_buffer_write_offset = output_rb.GetWriteOffset() / kOutputBytesPerBlock;
    if (wrote && output_rb.IsEmpty()) {
      data.output_buffer_valid = 0;  // Full: equal offsets would read as empty.
    }
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  const u32 subframe_decode_count_min = std::max(static_cast<u32>(1), data.subframe_decode_count);
  const i32 minimum_subframe_decode_count =
      static_cast<i32>(subframe_decode_count_min) + data.output_buffer_padding;

  if (minimum_subframe_decode_count > remaining_subframe_blocks_in_output_buffer_) {
    StoreContextMerged(data, initial_data, context_ptr);
    return true;
  }

  const bool drain_frame = Options().drain_frame;
  bool wrote_any = false;
  while (remaining_subframe_blocks_in_output_buffer_ >= minimum_subframe_decode_count) {
    const u32 pre_offset = data.input_buffer_read_offset;
    const u32 pre_buffer = data.current_buffer;
    const bool pre_valid_0 = data.input_buffer_0_valid;
    const bool pre_valid_1 = data.input_buffer_1_valid;
    const u8 pre_remaining = current_frame_remaining_subframes_;

    Decode(&data);
    const bool wrote = Consume(&output_rb, &data) > 0;
    wrote_any |= wrote;

    if (!drain_frame) {
      // apu.xma_drain_frame off: the kick ends when the input runs out, as before the fix.
      if (!data.IsAnyInputBufferValid() || data.error_status == 4) {
        break;
      }
      continue;
    }
    // Consume writes at most subframe_decode_count subframes a pass, so the pass that runs out of
    // input usually leaves part of the frame. Only a kick runs Work, so finish it now.
    if ((!data.IsAnyInputBufferValid() || data.error_status == 4) &&
        current_frame_remaining_subframes_ == 0 && !(no_more_input && ReleaseHeldFrame())) {
      break;
    }
    // A pass that neither moved the read position nor produced output would repeat forever.
    if (!wrote && pre_remaining == 0 && current_frame_remaining_subframes_ == 0 &&
        data.input_buffer_read_offset == pre_offset && data.current_buffer == pre_buffer &&
        data.input_buffer_0_valid == pre_valid_0 && data.input_buffer_1_valid == pre_valid_1) {
      ++stats_.stalls;
      break;
    }
  }

  data.output_buffer_write_offset = output_rb.GetWriteOffset() / kOutputBytesPerBlock;

  if (wrote_any && output_rb.IsEmpty()) {
    data.output_buffer_valid = 0;
  }

  StoreContextMerged(data, initial_data, context_ptr);
  return true;
}

void XMAContext::Enable() {
  std::lock_guard<std::mutex> lock(lock_);
  SetEnabled(true);
}

bool XMAContext::WaitIdle(bool poll) {
  if (poll) {
    return std::unique_lock(lock_, std::try_to_lock).owns_lock();
  }
  std::scoped_lock lock(lock_);
  return true;
}

bool XMAContext::HasDecoder() {
  std::lock_guard<std::mutex> lock(lock_);
  return av_context_ != nullptr;
}

void XMAContext::Clear() {
  std::lock_guard<std::mutex> lock(lock_);
  REXAPU_DEV("XMAContext: reset context {}", GetID());

  auto context_ptr = GetAddressSpace()->TranslateVirtual(GetGuestPtr());
  XMA_CONTEXT_DATA data(context_ptr);
  ClearLocked(&data);
  data.Store(context_ptr);
}

void XMAContext::ClearLocked(XMA_CONTEXT_DATA* data) {
  EndStreamDiagnostics("cleared");
  data->input_buffer_0_valid = 0;
  data->input_buffer_1_valid = 0;
  data->output_buffer_valid = 0;

  data->input_buffer_read_offset = kBitsPerPacketHeader;
  data->output_buffer_read_offset = 0;
  data->output_buffer_write_offset = 0;

  ResetDecoderState();
}

void XMAContext::ResetDecoderState() {
  if (!keeps_decoder_) {
    // The frame holds a buffer of the decoder.
    av_frame_unref(av_frame_);
    avcodec_free_context(&av_context_);
  } else if (av_context_) {
    av_context_->sample_rate = 0;
    av_context_->channels = 0;
  }
  raw_frame_.fill(0);
  decoded_frame_.fill(0);
  carry_frame_.fill(0);
  carry_valid_ = false;
  carry_output_ = 0;
  finishes_held_frame_ = false;
  pending_output_limit_ = 0;
  pending_start_skip_ = 0;
  current_frame_remaining_subframes_ = 0;
  loop_frame_output_limit_ = 0;
  loop_start_skip_pending_ = false;
}

void XMAContext::Disable() {
  std::lock_guard<std::mutex> lock(lock_);
  SetEnabled(false);
}

void XMAContext::Release() {
  std::lock_guard<std::mutex> lock(lock_);
  REX_ASSERT(IsAllocated());

  SetAllocated(false);
  EndStreamDiagnostics("released");
  ResetDecoderState();
  auto context_ptr = GetAddressSpace()->TranslateVirtual(GetGuestPtr());
  std::memset(context_ptr, 0, sizeof(XMA_CONTEXT_DATA));
}

void XMAContext::SwapInputBuffer(XMA_CONTEXT_DATA* data) {
  ++stats_.buffer_swaps;
  if (data->current_buffer == 0) {
    data->input_buffer_0_valid = 0;
  } else {
    data->input_buffer_1_valid = 0;
  }
  data->current_buffer ^= 1;
  data->input_buffer_read_offset = kBitsPerPacketHeader;
}

void XMAContext::UpdateLoopStatus(XMA_CONTEXT_DATA* data) {
  if (!IsAtLoopEnd(*data)) {
    return;
  }

  const u32 loop_start = std::max(kBitsPerPacketHeader, data->loop_start);

  data->input_buffer_read_offset = loop_start;
  loop_start_skip_pending_ = true;
  ++stats_.loop_jumps;

  if (data->loop_count < 255) {
    data->loop_count--;
  }
}

int XMAContext::GetSampleRate(int id) {
  return kIdToSampleRate[std::min(id, 3)];
}

i16 XMAContext::GetPacketNumber(size_t size, size_t bit_offset) {
  if (bit_offset < kBitsPerPacketHeader) {
    REX_ASSERT_ALWAYS();
    return -1;
  }
  if (bit_offset >= (size << 3)) {
    REX_ASSERT_ALWAYS();
    return -1;
  }
  size_t byte_offset = bit_offset >> 3;
  size_t packet_number = byte_offset / kBytesPerPacket;
  return static_cast<i16>(packet_number);
}

u32 XMAContext::GetCurrentInputBufferSize(XMA_CONTEXT_DATA* data) {
  return data->GetCurrentInputBufferPacketCount() * kBytesPerPacket;
}

u8* XMAContext::GetCurrentInputBuffer(XMA_CONTEXT_DATA* data) const {
  return GetAddressSpace()->TranslatePhysical(data->GetCurrentInputBufferAddress());
}

u32 XMAContext::GetAmountOfBitsToRead(u32 remaining_stream_bits, u32 frame_size) {
  return std::min(remaining_stream_bits, frame_size);
}

const u8* XMAContext::GetNextPacket(XMA_CONTEXT_DATA* data, u32 next_packet_index,
                                    u32 current_input_packet_count) const {
  if (next_packet_index < current_input_packet_count) {
    return GetAddressSpace()->TranslatePhysical(data->GetCurrentInputBufferAddress()) +
           size_t{next_packet_index} * kBytesPerPacket;
  }

  const u8 next_buffer_index = data->current_buffer ^ 1;
  if (!data->IsInputBufferValid(next_buffer_index)) {
    return nullptr;
  }

  const u32 next_buffer_address = data->GetInputBufferAddress(next_buffer_index);
  if (!next_buffer_address) {
    REXAPU_FAIL(nullptr, "XMAContext {}: Buffer marked valid but has null pointer!", GetID());
  }

  return GetAddressSpace()->TranslatePhysical(next_buffer_address);
}

u32 XMAContext::GetNextPacketReadOffset(u8* buffer, u32 next_packet_index,
                                        u32 current_input_packet_count) {
  while (next_packet_index < current_input_packet_count) {
    u8* next_packet = buffer + size_t{next_packet_index} * kBytesPerPacket;
    const u32 packet_frame_offset = xma::GetPacketFrameOffset(next_packet);

    if (packet_frame_offset <= kMaxFrameSizeInBits) {
      return (next_packet_index * kBitsPerPacket) + packet_frame_offset;
    }
    next_packet_index++;
  }

  return kBitsPerPacketHeader;
}

memory::RingBuffer XMAContext::PrepareOutputRingBuffer(XMA_CONTEXT_DATA* data) {
  const u32 output_capacity = data->output_buffer_block_count * kOutputBytesPerBlock;
  const u32 output_read_offset = data->output_buffer_read_offset * kOutputBytesPerBlock;
  const u32 output_write_offset = data->output_buffer_write_offset * kOutputBytesPerBlock;

  if (output_capacity > kOutputMaxSizeBytes) {
    REXAPU_WARN(
        "XMAContext {}: Output buffer exceeds expected size! "
        "(size {}, max {})",
        GetID(), output_capacity, kOutputMaxSizeBytes);
  }

  u8* output_buffer = GetAddressSpace()->TranslatePhysical(data->output_buffer_ptr);

  memory::RingBuffer output_rb(output_buffer, output_capacity);
  output_rb.SetReadOffset(output_read_offset);
  output_rb.SetWriteOffset(output_write_offset);
  remaining_subframe_blocks_in_output_buffer_ =
      static_cast<i32>(output_rb.GetWriteCount() / kOutputBytesPerBlock);

  return output_rb;
}

PacketFrame XMAContext::GetPacketInfo(u8* packet, u32 frame_offset) {
  return ParsePacketFrames(packet, frame_offset, Options().split_header);
}

/**
 * Returns the size from which a frame counts as one, that of its own header. It is 1 with
 * REX_XMA_SHORT_FRAMES=0 (kill switch).
 */
static u64 SmallestFrameSize() {
  static const bool kRefusesShort = ReadEnvSwitch("REX_XMA_SHORT_FRAMES");
  return kRefusesShort ? XMAContext::kBitsPerFrameHeader : 1;
}

PacketFrame XMAContext::ParsePacketFrames(const u8* packet, u32 frame_offset, bool split_header) {
  PacketFrame packet_info = {};

  const u32 first_frame_offset = xma::GetPacketFrameOffset(packet);
  memory::BitStream stream(const_cast<u8*>(packet), kBitsPerPacket);
  stream.SetOffset(first_frame_offset);

  if (frame_offset < first_frame_offset) {
    packet_info.current_frame = 0;
    packet_info.current_frame_size = first_frame_offset - frame_offset;
  }

  while (true) {
    if (stream.GetBitsRemaining() < kBitsPerFrameHeader) {
      // A frame starting in the last 14 bits has its size header cut by the packet end. Count it,
      // or the frame before it looks like the packet's last and this one is skipped. Size 0 sends
      // it to the split header path of Decode. XMA2 packets also get it from their frame count.
      // This covers upstream's XMA1 split header fix (7098dd81) and XMA2 packets alike.
      if (split_header && stream.GetBitsRemaining() > 0) {
        if (stream.GetOffsetBits() == frame_offset) {
          packet_info.current_frame = packet_info.frame_count;
          packet_info.current_frame_size = 0;
        }
        packet_info.frame_count++;
      }
      break;
    }

    const u64 frame_size = stream.Peek(kBitsPerFrameHeader);
    // A size counts its own header, so a smaller one is no frame, like 0.
    if (frame_size < SmallestFrameSize() || frame_size == xma::kMaxFrameLength) {
      break;
    }

    if (stream.GetOffsetBits() == frame_offset) {
      packet_info.current_frame = packet_info.frame_count;
      packet_info.current_frame_size = static_cast<u32>(frame_size);
    }

    packet_info.frame_count++;

    if (frame_size > stream.GetBitsRemaining()) {
      break;
    }

    stream.Advance(frame_size - 1);

    if (stream.Read(1) == 0) {
      break;
    }
  }

  if (xma::IsPacketXMA2Type(packet)) {
    const u8 xma2_frame_count = xma::GetPacketFrameCount(packet);
    if (xma2_frame_count > packet_info.frame_count) {
      if (packet_info.current_frame_size == 0) {
        packet_info.current_frame = packet_info.frame_count;
      }
      packet_info.frame_count = xma2_frame_count;
    }
  }
  return packet_info;
}

void XMAContext::StoreContextMerged(const XMA_CONTEXT_DATA& data,
                                    const XMA_CONTEXT_DATA& initial_data, u8* context_ptr) {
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

  fresh.Store(context_ptr);
}

u8 XMAContext::Consume(memory::RingBuffer* output_rb, const XMA_CONTEXT_DATA* data) {
  if (!current_frame_remaining_subframes_) {
    return 0;
  }

  // With REX_XMA_FRAME_CHANNELS=0 the rest of a frame has the channels set now (kill switch).
  static const bool kKeepsChannels = ReadEnvSwitch("REX_XMA_FRAME_CHANNELS");
  if (!kKeepsChannels) {
    raw_frame_is_stereo_ = static_cast<u8>(data->is_stereo);
  }

  if (loop_frame_output_limit_ > 0) {
    const u8 total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock) << raw_frame_is_stereo_;
    const u8 consumed = total_subframes - current_frame_remaining_subframes_;
    if (consumed >= loop_frame_output_limit_) {
      remaining_subframe_blocks_in_output_buffer_ -= data->output_buffer_padding;
      current_frame_remaining_subframes_ = 0;
      loop_frame_output_limit_ = 0;
      return 0;
    }
  }

  const u8 subframe_decode_count_min = std::max(static_cast<u32>(1), data->subframe_decode_count);
  i8 subframes_to_write = std::min(static_cast<i8>(current_frame_remaining_subframes_),
                                   static_cast<i8>(subframe_decode_count_min));

  if (loop_frame_output_limit_ > 0) {
    const u8 total_subframes = (kBytesPerFrameChannel / kOutputBytesPerBlock) << raw_frame_is_stereo_;
    const u8 consumed = total_subframes - current_frame_remaining_subframes_;
    const i8 remaining_until_limit = static_cast<i8>(loop_frame_output_limit_ - consumed);
    if (subframes_to_write > remaining_until_limit) {
      subframes_to_write = remaining_until_limit;
    }
  }

  const i8 raw_frame_read_offset = static_cast<i8>(
      static_cast<i32>((kBytesPerFrameChannel / kOutputBytesPerBlock) << raw_frame_is_stereo_) -
      current_frame_remaining_subframes_);
  REX_ASSERT(raw_frame_read_offset >= 0);

  const u8* written =
      raw_frame_.data() + static_cast<i64>(kOutputBytesPerBlock) * raw_frame_read_offset;
  const size_t written_size = static_cast<size_t>(subframes_to_write) * kOutputBytesPerBlock;
  output_rb->Write(written, written_size);
  stats_.blocks_written += static_cast<u64>(subframes_to_write);
  DumpOutput(written, written_size, data);

  current_frame_remaining_subframes_ -= subframes_to_write;
  if (loop_frame_output_limit_ > 0 && raw_frame_read_offset + subframes_to_write >= loop_frame_output_limit_) {
    // What lies past the limit is never output, so the frame ends here and not at the next call.
    current_frame_remaining_subframes_ = 0;
    loop_frame_output_limit_ = 0;
  }
  const i8 headroom = current_frame_remaining_subframes_ == 0
                          ? static_cast<i8>(data->output_buffer_padding)
                          : i8{0};
  remaining_subframe_blocks_in_output_buffer_ -= subframes_to_write + headroom;
  return static_cast<u8>(subframes_to_write);
}

int XMAContext::PrepareDecoder(int sample_rate, bool is_two_channel) {
  sample_rate = GetSampleRate(sample_rate);

  u32 channels = is_two_channel ? 2 : 1;
  if (!av_context_ || av_context_->sample_rate != sample_rate ||
      av_context_->channels != static_cast<int>(channels)) {
    REXAPU_DEV("XMAContext {}: Codec reinit, rate {} to {}, channels {} to {}", GetID(),
               av_context_ ? av_context_->sample_rate : 0, sample_rate,
               av_context_ ? av_context_->channels : 0, channels);
    avcodec_free_context(&av_context_);
    av_context_ = avcodec_alloc_context3(av_codec_);
    if (!av_context_) {
      REXAPU_FAIL(-1, "XMAContext {}: Couldn't allocate context", GetID());
    }

    av_context_->sample_rate = sample_rate;
    av_context_->channels = static_cast<int>(channels);
    av_context_->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;

    if (avcodec_open2(av_context_, av_codec_, nullptr) < 0) {
      REXAPU_FAIL(-1, "XMAContext: Failed to reopen FFmpeg context");
    }
    ++stats_.codec_reinits;
    return 1;
  }
  return 0;
}

void XMAContext::PreparePacket(u32 frame_size, u32 frame_padding) {
  av_packet_->data = xma_frame_.data();
  av_packet_->size = static_cast<int>(1 + ((frame_padding + frame_size) / 8) +
                                      (((frame_padding + frame_size) % 8) ? 1 : 0));

  auto padding_end = av_packet_->size * 8 - (8 + frame_padding + frame_size);
  REX_ASSERT(padding_end < 8);
  xma_frame_[0] = ((frame_padding & 7) << 5) | ((padding_end & 7) << 2);
}

bool XMAContext::DecodePacket(AVCodecContext* av_context, const AVPacket* av_packet,
                              AVFrame* av_frame) const {
  auto ret = avcodec_send_packet(av_context, av_packet);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_FAIL(false, "XMAContext {}: Error sending packet for decoding, {} ({})", GetID(), errbuf,
                ret);
  }
  ret = avcodec_receive_frame(av_context, av_frame);

  if (ret == AVERROR(EAGAIN)) {
    return false;
  }
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_FAIL(false, "XMAContext {}: Error during decoding, {} ({})", GetID(), errbuf, ret);
  }
  return true;
}

void XMAContext::Decode(XMA_CONTEXT_DATA* data) {
  REX_PROFILE_SCOPE("apu");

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

  u8* current_input_buffer = GetCurrentInputBuffer(data);

  input_buffer_.fill(0);

  const bool is_loop_end_frame = IsAtLoopEnd(*data);

  if (!data->output_buffer_block_count) {
    REXAPU_ERROR("XMAContext {}: Received 0 for output_buffer_block_count!", GetID());
    return;
  }

  if (data->input_buffer_read_offset < kBitsPerPacketHeader) {
    data->input_buffer_read_offset = kBitsPerPacketHeader;
  }

  const u32 current_input_size = GetCurrentInputBufferSize(data);
  const u32 current_input_packet_count = current_input_size / kBytesPerPacket;

  if (data->input_buffer_read_offset >= size_t{current_input_size} * 8) {
    REXAPU_ERROR("XMAContext {}: Input read offset {} is at or past the end of the input buffer",
                 GetID(), static_cast<u32>(data->input_buffer_read_offset));
    SwapInputBuffer(data);
    return;
  }

  const i16 packet_index = GetPacketNumber(current_input_size, data->input_buffer_read_offset);

  if (packet_index == -1) {
    REXAPU_ERROR("XMAContext {}: Invalid packet index, input read offset {}", GetID(),
                 static_cast<u32>(data->input_buffer_read_offset));
    return;
  }

  u8* packet = current_input_buffer + static_cast<size_t>(packet_index) * kBytesPerPacket;
  const u32 packet_first_frame_offset = xma::GetPacketFrameOffset(packet);
  u32 relative_offset = data->input_buffer_read_offset % kBitsPerPacket;
  const u8 skip_count = xma::GetPacketSkipCount(packet);
  const bool substream_skip = Options().substream_skip;

  if (xma::IsPacketXMA2Type(packet)) {
    ++stats_.xma2_packets;
  } else {
    ++stats_.xma1_packets;
  }
  if (skip_count == 0xFF) {
    ++stats_.full_skip_packets;
  } else if (skip_count > 0) {
    ++stats_.substream_packets;
  }

  // A position before the packet's first frame start, as after a jump to the stream's packet in
  // the next buffer, moves to that frame. A packet where no frame starts continues the stream at
  // the packet its skip count names.
  if (substream_skip && relative_offset < packet_first_frame_offset &&
      packet_first_frame_offset > kMaxFrameSizeInBits && skip_count != 0xFF) {
    bool in_other_buffer = false;
    const u32 next_input_offset = FindNextFrame(data, packet_index + skip_count + 1u,
                                                current_input_packet_count, &in_other_buffer);
    if (in_other_buffer) {
      SwapInputBuffer(data);
    }
    data->input_buffer_read_offset = next_input_offset;
    return;
  }

  if (relative_offset < packet_first_frame_offset) {
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + packet_first_frame_offset;
    relative_offset = packet_first_frame_offset;
  }

  if (skip_count == 0xFF) {
    if (substream_skip) {
      bool in_other_buffer = false;
      u32 next_input_offset =
          FindNextFrame(data, packet_index + 1u, current_input_packet_count, &in_other_buffer);
      if (in_other_buffer) {
        SwapInputBuffer(data);
      }
      data->input_buffer_read_offset = next_input_offset;
      return;
    }
    u32 next_input_offset =
        GetNextPacketReadOffset(current_input_buffer, packet_index + 1, current_input_packet_count);
    if (next_input_offset == kBitsPerPacketHeader) {
      SwapInputBuffer(data);
    }
    data->input_buffer_read_offset = next_input_offset;
    return;
  }

  PacketFrame packet_info = GetPacketInfo(packet, relative_offset);
  const u32 packet_to_skip = skip_count + 1;
  const u32 next_packet_index = packet_index + packet_to_skip;

  if (packet_info.current_frame_size == 0) {
    const u8* next_packet =
        substream_skip ? GetStreamPacket(data, next_packet_index, current_input_packet_count).packet
                       : GetNextPacket(data, next_packet_index, current_input_packet_count);
    if (!next_packet) {
      SwapInputBuffer(data);
      return;
    }
    std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);
    std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                kBytesPerPacketData);

    memory::BitStream combined(input_buffer_.data(),
                               size_t{kBitsPerPacket - kBitsPerPacketHeader} * 2);
    combined.SetOffset(relative_offset - kBitsPerPacketHeader);

    u64 frame_size = combined.Peek(kBitsPerFrameHeader);
    if (frame_size == xma::kMaxFrameLength) {
      data->error_status = 4;
      return;
    }
    packet_info.current_frame_size =
        frame_size < SmallestFrameSize() ? 0 : static_cast<u32>(frame_size);
  }

  memory::BitStream stream(current_input_buffer,
                           (static_cast<size_t>(packet_index) + 1) * kBitsPerPacket);
  stream.SetOffset(data->input_buffer_read_offset);

  const u64 bits_to_copy = GetAmountOfBitsToRead(static_cast<u32>(stream.GetBitsRemaining()),
                                                 packet_info.current_frame_size);

  if (bits_to_copy == 0) {
    REXAPU_ERROR("XMAContext {}: There are no bits to copy!", GetID());
    SwapInputBuffer(data);
    return;
  }

  if (packet_info.IsLastFrameInPacket()) {
    if (stream.GetBitsRemaining() < packet_info.current_frame_size) {
      const u8* next_packet =
          substream_skip
              ? GetStreamPacket(data, next_packet_index, current_input_packet_count).packet
              : GetNextPacket(data, next_packet_index, current_input_packet_count);
      if (!next_packet) {
        data->error_status = 4;
        ++stats_.no_input_stops;
        return;
      }
      std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                  kBytesPerPacketData);
    }
  }

  std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);

  stream =
      memory::BitStream(input_buffer_.data(), size_t{kBitsPerPacket - kBitsPerPacketHeader} * 2);
  stream.SetOffset(relative_offset - kBitsPerPacketHeader);

  xma_frame_.fill(0);

  const u32 padding_start =
      static_cast<u8>(stream.Copy(xma_frame_.data() + 1, packet_info.current_frame_size));

  decoded_frame_.fill(0);

  if (PrepareDecoder(data->sample_rate, static_cast<bool>(data->is_stereo)) == 1) {
    // A reopened codec restarts its output, so the carried tail is stale.
    carry_valid_ = false;
  }
  PreparePacket(packet_info.current_frame_size, padding_start);
  const bool decoded = av_context_ && DecodePacket(av_context_, av_packet_, av_frame_);
  if (decoded) {
    ++stats_.frames_decoded;
    ConvertFrame(reinterpret_cast<const u8**>(&av_frame_->data), static_cast<bool>(data->is_stereo),
                 decoded_frame_.data());

    const size_t pad_bytes = kDecoderStartPadding * kBytesPerSample << data->is_stereo;
    const size_t carry_bytes = (kBytesPerFrameChannel << data->is_stereo) - pad_bytes;

    const u8 decoded_output_limit =
        is_loop_end_frame ? static_cast<u8>((data->loop_subframe_end + 1) << data->is_stereo) : 0;
    const u8 decoded_start_skip =
        loop_start_skip_pending_ ? static_cast<u8>(data->loop_subframe_skip << data->is_stereo) : 0;
    loop_start_skip_pending_ = false;

    if (carry_valid_) {
      std::memcpy(raw_frame_.data(), carry_frame_.data(), carry_bytes);
      std::memcpy(raw_frame_.data() + carry_bytes, decoded_frame_.data(), pad_bytes);

      raw_frame_is_stereo_ = static_cast<u8>(data->is_stereo);
      current_frame_remaining_subframes_ = 4 << data->is_stereo;
      loop_frame_output_limit_ = pending_output_limit_;
      current_frame_remaining_subframes_ -= std::min(std::max(pending_start_skip_, carry_output_),
                                                     current_frame_remaining_subframes_);
    }

    std::memcpy(carry_frame_.data(), decoded_frame_.data() + pad_bytes, carry_bytes);
    carry_valid_ = true;
    carry_output_ = 0;
    carry_is_stereo_ = static_cast<u8>(data->is_stereo);
    pending_output_limit_ = decoded_output_limit;
    pending_start_skip_ = decoded_start_skip;
  } else {
    // A skipped frame breaks adjacency, so the carry is discarded.
    carry_valid_ = false;
    ++stats_.decode_failures;
  }

  if (is_loop_end_frame) {
    UpdateLoopStatus(data);
    return;
  }

  if (!packet_info.IsLastFrameInPacket()) {
    const u32 next_frame_offset = (data->input_buffer_read_offset + bits_to_copy) % kBitsPerPacket;
    data->input_buffer_read_offset = (packet_index * kBitsPerPacket) + next_frame_offset;
    return;
  }

  if (substream_skip) {
    bool in_other_buffer = false;
    u32 next_input_offset =
        FindNextFrame(data, next_packet_index, current_input_packet_count, &in_other_buffer);
    if (in_other_buffer) {
      SwapInputBuffer(data);
      // No stream position in the other buffer: start at its first frame, as before.
      if (next_input_offset == kBitsPerPacketHeader && data->IsCurrentInputBufferValid()) {
        next_input_offset = xma::GetPacketFrameOffset(
            GetAddressSpace()->TranslatePhysical(data->GetCurrentInputBufferAddress()));
        if (next_input_offset > kMaxFrameSizeInBits) {
          SwapInputBuffer(data);
          return;
        }
      }
    }
    data->input_buffer_read_offset = next_input_offset;
    return;
  }

  u32 next_input_offset =
      GetNextPacketReadOffset(current_input_buffer, next_packet_index, current_input_packet_count);

  if (next_input_offset == kBitsPerPacketHeader) {
    SwapInputBuffer(data);
    if (data->IsAnyInputBufferValid()) {
      next_input_offset = xma::GetPacketFrameOffset(
          GetAddressSpace()->TranslatePhysical(data->GetCurrentInputBufferAddress()));

      if (next_input_offset > kMaxFrameSizeInBits) {
        SwapInputBuffer(data);
        return;
      }
    }
  }
  data->input_buffer_read_offset = next_input_offset;
}

bool XMAContext::ReleaseHeldFrame() {
  if (!carry_valid_ || current_frame_remaining_subframes_ != 0) {
    return false;
  }
  const u8 total = 4 << carry_is_stereo_;
  const u8 whole = 2 << carry_is_stereo_;  // Blocks that hold nothing of the next frame.
  const u8 limit = pending_output_limit_ != 0 ? pending_output_limit_ : total;
  const u8 begin = std::max(pending_start_skip_, carry_output_);
  const u8 end = finishes_held_frame_ ? limit : std::min(limit, whole);
  carry_output_ = std::max(carry_output_, end);
  if (begin >= end) {
    return false;
  }
  const size_t pad_bytes = size_t{kDecoderStartPadding} * kBytesPerSample << carry_is_stereo_;
  const size_t carry_bytes = (size_t{kBytesPerFrameChannel} << carry_is_stereo_) - pad_bytes;
  std::memcpy(raw_frame_.data(), carry_frame_.data(), carry_bytes);
  std::memset(raw_frame_.data() + carry_bytes, 0, pad_bytes);

  raw_frame_is_stereo_ = carry_is_stereo_;
  current_frame_remaining_subframes_ = total - begin;
  loop_frame_output_limit_ = end < total ? end : 0;
  if (end == limit) {
    carry_valid_ = false;
    ++stats_.held_frames_released;
  }
  return true;
}

XMAContext::PacketRef XMAContext::GetStreamPacket(XMA_CONTEXT_DATA* data, u32 packet_index,
                                                  u32 current_input_packet_count) const {
  PacketRef ref;
  ref.buffer_index = static_cast<u8>(data->current_buffer);
  ref.packet_index = packet_index;
  if (packet_index >= current_input_packet_count) {
    ref.in_other_buffer = true;
    ref.buffer_index ^= 1;
    ref.packet_index = packet_index - current_input_packet_count;
  }
  if (!data->IsInputBufferValid(ref.buffer_index)) {
    return ref;
  }
  const u32 address = data->GetInputBufferAddress(ref.buffer_index);
  if (!address || ref.packet_index >= data->GetInputBufferPacketCount(ref.buffer_index)) {
    return ref;
  }
  ref.packet =
      GetAddressSpace()->TranslatePhysical(address) + size_t{ref.packet_index} * kBytesPerPacket;
  return ref;
}

u32 XMAContext::FindNextFrame(XMA_CONTEXT_DATA* data, u32 next_packet_index,
                              u32 current_input_packet_count, bool* in_other_buffer) {
  *in_other_buffer = false;
  u32 index = next_packet_index;
  // Each step moves at least one packet on, and a buffer holds at most 4095.
  for (u32 guard = 0; guard < 2 * 4096; ++guard) {
    const PacketRef ref = GetStreamPacket(data, index, current_input_packet_count);
    if (ref.in_other_buffer) {
      *in_other_buffer = true;
      if (!ref.packet) {
        // The next buffer is not valid yet, or the stream has no packet in it. Point at the stream's
        // packet so the decode after the title fills the buffer starts there.
        if (!data->IsInputBufferValid(ref.buffer_index) &&
            ref.packet_index < data->GetInputBufferPacketCount(ref.buffer_index)) {
          return ref.packet_index * kBitsPerPacket + kBitsPerPacketHeader;
        }
        return kBitsPerPacketHeader;
      }
    } else if (!ref.packet) {
      return kBitsPerPacketHeader;
    }
    const u32 frame_offset = xma::GetPacketFrameOffset(ref.packet);
    if (frame_offset <= kMaxFrameSizeInBits) {
      return ref.packet_index * kBitsPerPacket + frame_offset;
    }
    // No frame starts in this packet. Its own skip count names the stream's next packet.
    const u8 skip = xma::GetPacketSkipCount(ref.packet);
    if (skip == 0xFF) {
      *in_other_buffer = true;
      return kBitsPerPacketHeader;
    }
    if (ref.in_other_buffer) {
      // Stay inside the other buffer: indices past it have no defined stream position.
      if (ref.packet_index + skip + 1u >= data->GetInputBufferPacketCount(ref.buffer_index)) {
        return kBitsPerPacketHeader;
      }
    }
    index += skip + 1u;
  }
  return kBitsPerPacketHeader;
}

void XMAContext::LogEvent(const char* event) {
  const u32 limit = Options().log_kicks;
  if (limit == 0 || events_logged_.load(std::memory_order_relaxed) >= limit) {
    return;
  }
  const u32 n = events_logged_.fetch_add(1, std::memory_order_relaxed);
  if (n >= limit) {
    return;
  }
  const XMA_CONTEXT_DATA d(GetAddressSpace()->TranslateVirtual(GetGuestPtr()));
  REXAPU_INFO(
      "XMA ctx {} {} #{}: in0 {:08X} x{} v{} in1 {:08X} x{} v{} cur {} rd {} | rate {} stereo {} "
      "sdc {} pad {} | out {:08X} blocks {} rd {} wr {} v{} | loop {} {}..{} sf_end {} sf_skip {} | "
      "err {} perr {} meta {} | pending_subframes {}",
      GetID(), event, n, d.input_buffer_0_ptr, d.input_buffer_0_packet_count,
      d.input_buffer_0_valid, d.input_buffer_1_ptr, d.input_buffer_1_packet_count,
      d.input_buffer_1_valid, d.current_buffer, d.input_buffer_read_offset,
      GetSampleRate(d.sample_rate), d.is_stereo, d.subframe_decode_count, d.output_buffer_padding,
      d.output_buffer_ptr, d.output_buffer_block_count, d.output_buffer_read_offset,
      d.output_buffer_write_offset, d.output_buffer_valid, d.loop_count, d.loop_start, d.loop_end,
      d.loop_subframe_end, d.loop_subframe_skip, d.error_status, d.parser_error_status,
      d.packet_metadata, current_frame_remaining_subframes_);
  if (n + 1 == limit) {
    REXAPU_INFO("XMA ctx {}: apu.xma_log_kicks budget of {} used", GetID(), limit);
  }
}

void XMAContext::LogStats(const char* reason) {
  std::unique_lock lock(lock_, std::try_to_lock);
  if (!lock.owns_lock()) {
    return;
  }
  LogStatsLocked(reason);
}

void XMAContext::LogStatsLocked(const char* reason) {
  if (!Options().stats || stats_.kicks == logged_stats_.kicks) {
    return;
  }
  const XMAContextStats& t = stats_;
  const f64 rms = signal_samples_ ? std::sqrt(signal_sum_squares_ / signal_samples_) : 0.0;
  const f64 rms_db = rms > 1e-6 ? 20.0 * std::log10(rms) : -120.0;
  const f64 zcr = signal_samples_ > 1 ? static_cast<f64>(signal_zero_crossings_) /
                                            static_cast<f64>(signal_samples_ - 1)
                                      : 0.0;
  // Output since the last line against the stream's rate. A voice that plays all the time reads
  // about 100%; much less while it plays means the title asks for audio slower than real time.
  const auto now = std::chrono::steady_clock::now();
  f64 realtime = 0.0;
  if (logged_stats_.kicks && t.sample_rate && t.channels) {
    const f64 seconds = std::chrono::duration<f64>(now - logged_time_).count();
    const f64 samples = static_cast<f64>(t.blocks_written - logged_stats_.blocks_written) *
                        kOutputBytesPerBlock / (2.0 * t.channels);
    realtime = seconds > 0.0 ? 100.0 * samples / seconds / t.sample_rate : 0.0;
  }
  REXAPU_INFO(
      "XMA ctx {} [{}] {} Hz {}ch sdc {} pad {} out_blocks {} loop {} | kicks {} frames {} "
      "fail {} blocks {} loops {} swaps {} skipFF {} substream {} xma2 {} xma1 {} nodata {} "
      "stalls {} reinit {} refused {} held {} | output {:.0f}% of real time since the last line | ch0 rms {:.1f} "
      "dBFS peak {:.3f} zcr {:.3f}",
      GetID(), reason, t.sample_rate, t.channels, t.subframe_decode_count, t.output_padding,
      t.output_blocks, t.loop_count, t.kicks, t.frames_decoded, t.decode_failures,
      t.blocks_written, t.loop_jumps, t.buffer_swaps, t.full_skip_packets, t.substream_packets,
      t.xma2_packets, t.xma1_packets, t.no_input_stops, t.stalls, t.codec_reinits,
      t.refused_kicks, t.held_frames_released, realtime, rms_db, signal_peak_, zcr);
  logged_stats_ = stats_;
  logged_time_ = now;
}

void XMAContext::EndStreamDiagnostics(const char* reason) {
  LogStatsLocked(reason);
  if (wav_) {
    wav_->Close();
  }
  if (stats_.kicks > 0) {
    ++stream_sequence_;
  }
  stats_ = {};
  logged_stats_ = {};
  signal_samples_ = 0;
  signal_zero_crossings_ = 0;
  signal_sum_squares_ = 0.0;
  signal_peak_ = 0.0f;
  signal_last_ = 0;
}

void XMAContext::DumpOutput(const u8* bytes, size_t size, const XMA_CONTEXT_DATA* data) {
  const XMAOptions& options = Options();
  const u32 channels = 1u + data->is_stereo;
  if (options.stats) {
    // First channel of big endian int16 frames.
    const size_t stride = size_t{2} * channels;
    for (size_t i = 0; i + 1 < size; i += stride) {
      const i16 sample = static_cast<i16>((u16{bytes[i]} << 8) | bytes[i + 1]);
      if (signal_samples_ > 0 && ((sample >= 0) != (signal_last_ >= 0))) {
        ++signal_zero_crossings_;
      }
      signal_last_ = sample;
      const f64 value = sample / 32768.0;
      signal_sum_squares_ += value * value;
      signal_peak_ = std::max(signal_peak_, static_cast<f32>(std::fabs(value)));
      ++signal_samples_;
    }
  }
  if (options.dump_dir.empty()) {
    return;
  }
  const u32 rate = static_cast<u32>(GetSampleRate(data->sample_rate));
  if (!wav_) {
    wav_ = std::make_unique<apu::WavWriter>();
  }
  if (!wav_->IsOpen() || wav_->GetSampleRate() != rate || wav_->GetChannels() != channels) {
    if (wav_->IsOpen()) {
      wav_->Close();
      ++stream_sequence_;
    }
    if (g_dumped_streams.load(std::memory_order_relaxed) >= options.dump_max_streams) {
      return;
    }
    if (g_dumped_streams.fetch_add(1, std::memory_order_relaxed) + 1 == options.dump_max_streams) {
      REXAPU_WARN("XMA: apu.dump_max_streams ({}) reached, later streams are not written",
                  options.dump_max_streams);
    }
    const auto path = options.dump_dir / "xma" /
                      std::format("ctx{:03}_s{:04}_{}hz_{}ch.wav", GetID(), stream_sequence_, rate,
                                  channels);
    if (!wav_->Open(path, rate, channels, apu::WavWriter::Format::kPcm16)) {
      REXAPU_WARN("XMA ctx {}: cannot write {}", GetID(), path.string());
      return;
    }
  }
  wav_->WriteBigEndianPcm16(bytes, size);
}

void XMAContext::ConvertFrame(const u8** samples, bool is_two_channel, u8* output_buffer) {
  constexpr f32 kScale = (1 << 15) - 1;
  auto out = reinterpret_cast<i16*>(output_buffer);

  static_assert(kSamplesPerFrame % 8 == 0);
  const auto in_channel_0 = reinterpret_cast<const f32*>(samples[0]);
  const simde__m128 scale_mm = simde_mm_set1_ps(kScale);
  if (is_two_channel) {
    const auto in_channel_1 = reinterpret_cast<const f32*>(samples[1]);
    const simde__m128i shufmask =
        simde_mm_set_epi8(14, 15, 6, 7, 12, 13, 4, 5, 10, 11, 2, 3, 8, 9, 0, 1);
    for (u32 i = 0; i < kSamplesPerFrame; i += 4) {
      simde__m128 in_mm0 = simde_mm_loadu_ps(&in_channel_0[i]);
      simde__m128 in_mm1 = simde_mm_loadu_ps(&in_channel_1[i]);
      in_mm0 = simde_mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = simde_mm_mul_ps(in_mm1, scale_mm);
      simde__m128i out_mm0 = simde_mm_cvtps_epi32(in_mm0);
      simde__m128i out_mm1 = simde_mm_cvtps_epi32(in_mm1);
      simde__m128i out_mm = simde_mm_packs_epi32(out_mm0, out_mm1);
      out_mm = simde_mm_shuffle_epi8(out_mm, shufmask);
      simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(&out[size_t{i} * 2]), out_mm);
    }
  } else {
    const simde__m128i shufmask =
        simde_mm_set_epi8(14, 15, 12, 13, 10, 11, 8, 9, 6, 7, 4, 5, 2, 3, 0, 1);
    for (u32 i = 0; i < kSamplesPerFrame; i += 8) {
      simde__m128 in_mm0 = simde_mm_loadu_ps(&in_channel_0[i]);
      simde__m128 in_mm1 = simde_mm_loadu_ps(&in_channel_0[i + 4]);
      in_mm0 = simde_mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = simde_mm_mul_ps(in_mm1, scale_mm);
      simde__m128i out_mm0 = simde_mm_cvtps_epi32(in_mm0);
      simde__m128i out_mm1 = simde_mm_cvtps_epi32(in_mm1);
      simde__m128i out_mm = simde_mm_packs_epi32(out_mm0, out_mm1);
      out_mm = simde_mm_shuffle_epi8(out_mm, shufmask);
      simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(&out[i]), out_mm);
    }
  }
}

}  // namespace rex::kernel
