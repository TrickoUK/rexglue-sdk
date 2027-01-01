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

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

#include <rex/kernel/heap.h>
#include <rex/memory.h>
#include <rex/platform/thread.h>
#include <rex/platform/sync.h>

struct AVCodec;
struct AVCodecParserContext;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;

namespace rex::apu {
class WavWriter;
}  // namespace rex::apu

namespace rex::kernel {

/**
 * Decoder fixes and diagnostics, read from the apu settings when the APU starts. The defaults are
 * the fixes on and the diagnostics off.
 */
struct XMAOptions {
  /** apu.xma_substream_skip: follow the packet skip chain, across the input buffer boundary too. */
  bool substream_skip = true;
  /** apu.xma_split_header: count a frame whose header crosses the packet boundary. */
  bool split_header = true;
  /** apu.xma_drain_frame: finish the current frame before a kick ends, end a stalled kick. */
  bool drain_frame = true;
  /** apu.xma_stats */
  bool stats = false;
  /** apu.xma_log_kicks */
  u32 log_kicks = 0;
  /** apu.dump_dir, empty for none */
  std::filesystem::path dump_dir;
  /** apu.dump_max_streams */
  u32 dump_max_streams = 512;
};

/** Counters of one XMA stream, from the context's allocation or clear to its next one. */
struct XMAContextStats {
  u64 kicks = 0;
  u64 frames_decoded = 0;
  u64 decode_failures = 0;   /**< Frames FFmpeg rejected or held back */
  u64 blocks_written = 0;    /**< 256 byte output blocks */
  u64 loop_jumps = 0;
  u64 buffer_swaps = 0;
  u64 full_skip_packets = 0; /**< Packets with skip count 0xFF */
  u64 substream_packets = 0; /**< Packets with a skip count from 1 to 0xFE, a multi-stream buffer */
  u64 xma2_packets = 0;
  u64 xma1_packets = 0;
  u64 no_input_stops = 0;    /**< error_status 4, a split frame with no next packet */
  u64 stalls = 0;            /**< Kicks that ended because decoding made no progress */
  u64 codec_reinits = 0;
  u64 held_frames_released = 0; /**< Last frames output by a kick without input */
  u64 refused_kicks = 0;     /**< Kicks with an output offset outside the buffer */
  u32 sample_rate = 0;
  u32 channels = 0;
  u32 subframe_decode_count = 0;
  u32 output_padding = 0;
  u32 output_blocks = 0;
  u32 loop_count = 0;
};

/**
 * Loop points as the title passes them, 12 big endian bytes. XMASetLoopData takes a pointer to
 * one and XMAInitializeContext reads the one embedded in XMA_CONTEXT_INIT.
 */
struct XMA_LOOP_DATA {
  be_u32 loop_start;
  be_u32 loop_end;
  u8 loop_count;
  u8 loop_subframe_end;
  u8 loop_subframe_skip;
};
REX_STATIC_ASSERT_SIZE(XMA_LOOP_DATA, 12);

/**
 * XMA context as laid out in physical memory, 64 bytes of big endian bitfields.
 * Loaded byte swapped so the bitfields apply.
 */
struct XMA_CONTEXT_DATA {
  // DWORD 0
  u32 input_buffer_0_packet_count : 12; /**< XMASetInputBuffer0, 2KB packets, max 4095 */
  u32 loop_count : 8;
  u32 input_buffer_0_valid : 1;
  u32 input_buffer_1_valid : 1;
  u32 output_buffer_block_count : 5; /**< SizeWrite in 256 byte blocks */
  /** XMAGetOutputBufferWriteOffset (OffsetWrite) */
  u32 output_buffer_write_offset : 5;

  // DWORD 1
  u32 input_buffer_1_packet_count : 12; /**< XMASetInputBuffer1, 2KB packets, max 4095 */
  /** XMAPlaybackSetLoop dwLoopSubframeEnd, the last loop frame plays subframes 0..end */
  u32 loop_subframe_end : 2;
  u32 unk_dword_1_a : 3;
  /**
   * XMAPlaybackSetLoop dwLoopSubframeSkip, subframes discarded at loop start.
   * 4 means a whole warm up frame (frame aligned loops).
   */
  u32 loop_subframe_skip : 3;
  u32 subframe_decode_count : 4;
  /** Extra output blocks reserved per decoded frame */
  u32 output_buffer_padding : 3;
  u32 sample_rate : 2; /**< Index into kIdToSampleRate */
  u32 is_stereo : 1;
  u32 unk_dword_1_c : 1;
  u32 output_buffer_valid : 1;

  // DWORD 2
  u32 input_buffer_read_offset : 26; /**< XMAGetInputBufferReadOffset */
  u32 error_status : 5;
  u32 error_set : 1;

  // DWORD 3
  u32 loop_start : 26; /**< XMASetLoopData LoopStartOffset, frame offset in bits */
  u32 parser_error_status : 5;
  u32 parser_error_set : 1;

  // DWORD 4
  u32 loop_end : 26;       /**< XMASetLoopData LoopEndOffset, frame offset in bits */
  u32 packet_metadata : 5; /**< XMAGetPacketMetadata */
  u32 current_buffer : 1;

  // DWORD 5
  u32 input_buffer_0_ptr; /**< Physical address */
  // DWORD 6
  u32 input_buffer_1_ptr; /**< Physical address */
  // DWORD 7
  u32 output_buffer_ptr; /**< Physical address */
  // DWORD 8
  u32 work_buffer_ptr;

  // DWORD 9
  /** XMAGetOutputBufferReadOffset (WriteBufferOffsetRead) */
  u32 output_buffer_read_offset : 5;
  u32 : 25;
  u32 stop_when_done : 1;
  u32 interrupt_when_done : 1;

  u32 unk_dwords_10_15[6];

  explicit XMA_CONTEXT_DATA(const void* ptr) {
    memory::copy_and_swap(reinterpret_cast<u32*>(this), reinterpret_cast<const u32*>(ptr),
                          sizeof(XMA_CONTEXT_DATA) / 4);
  }

  void Store(void* ptr) {
    memory::copy_and_swap(reinterpret_cast<u32*>(ptr), reinterpret_cast<const u32*>(this),
                          sizeof(XMA_CONTEXT_DATA) / 4);
  }

  /** Takes the five loop fields from the title's loop data, every other field keeps its value. */
  void SetLoopData(const XMA_LOOP_DATA& loop_data) {
    loop_start = loop_data.loop_start;
    loop_end = loop_data.loop_end;
    loop_count = loop_data.loop_count;
    loop_subframe_end = loop_data.loop_subframe_end;
    loop_subframe_skip = loop_data.loop_subframe_skip;
  }

  bool IsInputBufferValid(u8 buffer_index) const {
    return buffer_index == 0 ? input_buffer_0_valid : input_buffer_1_valid;
  }

  bool IsCurrentInputBufferValid() const { return IsInputBufferValid(current_buffer); }

  bool IsAnyInputBufferValid() const { return input_buffer_0_valid || input_buffer_1_valid; }

  u32 GetInputBufferAddress(u8 buffer_index) const {
    return buffer_index == 0 ? input_buffer_0_ptr : input_buffer_1_ptr;
  }

  u32 GetCurrentInputBufferAddress() const { return GetInputBufferAddress(current_buffer); }

  u32 GetInputBufferPacketCount(u8 buffer_index) const {
    return buffer_index == 0 ? input_buffer_0_packet_count : input_buffer_1_packet_count;
  }

  u32 GetCurrentInputBufferPacketCount() const { return GetInputBufferPacketCount(current_buffer); }

  bool IsConsumeOnlyContext() const {
    return (input_buffer_0_packet_count | input_buffer_1_packet_count) == 0;
  }
};
REX_STATIC_ASSERT_SIZE(XMA_CONTEXT_DATA, 64);

struct PacketFrame {
  u8 frame_count = 0;
  u8 current_frame = 0;
  u32 current_frame_size = 0;

  bool IsLastFrameInPacket() const { return frame_count == 0 || current_frame == frame_count - 1; }
};

static constexpr int kIdToSampleRate[4] = {24000, 32000, 44100, 48000};

/**
 * Decodes the stream of one XMA context.
 * XMA is based on WMA Pro and XMA2 is backward compatible with XMA1.
 */
class XMAContext {
 public:
  static const u32 kBytesPerPacket = 2048;
  static const u32 kBitsPerPacket = kBytesPerPacket * 8;
  static const u32 kBitsPerPacketHeader = 32;
  static const u32 kBitsPerFrameHeader = 15;
  static const u32 kBytesPerPacketHeader = 4;
  static const u32 kBytesPerPacketData = kBytesPerPacket - kBytesPerPacketHeader;

  static const u32 kBytesPerSample = 2;
  static const u32 kSamplesPerFrame = 512;
  static const u32 kSamplesPerSubframe = 128;
  static const u32 kBytesPerFrameChannel = kSamplesPerFrame * kBytesPerSample;
  static const u32 kBytesPerSubframeChannel = kSamplesPerSubframe * kBytesPerSample;

  static const u32 kOutputBytesPerBlock = 256;
  static const u32 kOutputMaxSizeBytes = 31 * kOutputBytesPerBlock;
  static const u32 kMaxFrameSizeInBits = 0x4000 - kBitsPerPacketHeader;

  /**
   * Start padding the bitstream declares, which the xmaframes decoder emits as output.
   * Uncorrected, each loop wrap loses its final 192 samples.
   */
  static const u32 kDecoderStartPadding = 192;
  static_assert(kDecoderStartPadding < kSamplesPerFrame,
                "start padding must fit inside 1 decoded frame");

  /**
   * Reports whether the read offset sits on the loop end. A loop end below the packet header means
   * the stream has none.
   *
   * @param data The context data.
   * @return True when the context loops and the read offset equals the loop end.
   */
  static bool IsAtLoopEnd(const XMA_CONTEXT_DATA& data) {
    return data.loop_count > 0 && data.loop_end >= kBitsPerPacketHeader &&
           data.input_buffer_read_offset == data.loop_end;
  }

  /**
   * Counts the frames that start in a packet and finds the one at a bit offset.
   *
   * @param packet The 2048 byte packet.
   * @param frame_offset Bit offset in the packet, header included.
   * @param split_header Counts a frame whose 15 bit size header is cut by the packet end
   *        (apu.xma_split_header). Its size is left 0.
   */
  static PacketFrame ParsePacketFrames(const u8* packet, u32 frame_offset, bool split_header);

  explicit XMAContext();
  ~XMAContext();

  int Setup(u32 id, kernel::GuestAddressSpace* memory, u32 guest_ptr);
  bool Work();

  void Enable();
  bool WaitIdle(bool poll);
  void Clear();
  void Disable();
  void Release();

  kernel::GuestAddressSpace* GetAddressSpace() const { return memory_; }

  u32 GetID() const { return id_; }
  u32 GetGuestPtr() const { return guest_ptr_; }
  bool IsAllocated() { return is_allocated_.load(std::memory_order_acquire); }
  /** Whether the context holds an FFmpeg decoder: from a stream's first frame to Clear or Release. */
  bool HasDecoder();
  bool IsEnabled() { return is_enabled_.load(std::memory_order_acquire); }

  void SetAllocated(bool is_allocated) {
    is_allocated_.store(is_allocated, std::memory_order_release);
  }
  void SetEnabled(bool is_enabled) { is_enabled_.store(is_enabled, std::memory_order_release); }

  void SignalWorkDone() {
    if (work_completion_event_) {
      work_completion_event_->Set();
    }
  }

  /** Sets the fixes and diagnostics. Call before the first kick. */
  void SetOptions(const XMAOptions* options) { options_ = options; }

  /**
   * Logs the stats of the stream since the last call, when it did anything. Skips a context that
   * is decoding right now.
   *
   * @param reason Text for the log line, such as "periodic" or "stream end".
   */
  void LogStats(const char* reason);

  /** Logs the context state for apu.xma_log_kicks, while the context's budget lasts. */
  void LogEvent(const char* event);

 private:
  void SwapInputBuffer(XMA_CONTEXT_DATA* data);
  const XMAOptions& Options() const;
  void LogStatsLocked(const char* reason);
  static int GetSampleRate(int id);
  static i16 GetPacketNumber(size_t size, size_t bit_offset);
  static u32 GetCurrentInputBufferSize(XMA_CONTEXT_DATA* data);

  PacketFrame GetPacketInfo(u8* packet, u32 frame_offset);
  u32 GetAmountOfBitsToRead(u32 remaining_stream_bits, u32 frame_size);
  const u8* GetNextPacket(XMA_CONTEXT_DATA* data, u32 next_packet_index,
                          u32 current_input_packet_count) const;
  u32 GetNextPacketReadOffset(u8* buffer, u32 next_packet_index, u32 current_input_packet_count);
  u8* GetCurrentInputBuffer(XMA_CONTEXT_DATA* data) const;

  /**
   * Decodes the stream. The decoder emits the start padding as output, so each block is realigned
   * by carrying the tail of the previous decoded block into the head of the next one.
   *
   * @param data The context data.
   */
  void Decode(XMA_CONTEXT_DATA* data);
  /**
   * Makes what can be output of the frame held back for its successor ready, for a kick without input.
   * The first such kick gets the blocks that are complete without the next frame: if the stream goes
   * on, it does so without a gap. The next one gets the rest, with silence for the 192 samples that
   * would come from the next frame.
   *
   * @return True when there is something to output.
   */
  bool ReleaseHeldFrame();
  u8 Consume(memory::RingBuffer* output_rb, const XMA_CONTEXT_DATA* data);
  void UpdateLoopStatus(XMA_CONTEXT_DATA* data);
  void ClearLocked(XMA_CONTEXT_DATA* data);

  /**
   * Packet of the stream at an index counted from the start of the current input buffer. An index
   * past the end of the current buffer continues in the other one at index minus the current
   * packet count, which is where a multi-stream buffer keeps the next packet of the same stream.
   */
  struct PacketRef {
    u8 buffer_index = 0;
    u32 packet_index = 0;
    bool in_other_buffer = false;
    const u8* packet = nullptr; /**< Null when that buffer is not valid or the index is past it */
  };
  PacketRef GetStreamPacket(XMA_CONTEXT_DATA* data, u32 packet_index,
                            u32 current_input_packet_count) const;

  /**
   * Finds the next frame start of the stream from a packet index on, following each frameless
   * packet's skip count so the walk stays on one stream of a multi-stream buffer.
   *
   * @param in_other_buffer Set when the walk ran past the current buffer. The returned offset is
   *        then in the other buffer: the frame start when that buffer is valid, else the start of
   *        the stream's packet, which the next decode moves to the frame start.
   * @return The read offset, or kBitsPerPacketHeader of the other buffer when the stream has no
   *         frame start left (the old behaviour).
   */
  u32 FindNextFrame(XMA_CONTEXT_DATA* data, u32 next_packet_index, u32 current_input_packet_count,
                    bool* in_other_buffer);

  /** Per stream diagnostics: stats, WAV output. */
  void EndStreamDiagnostics(const char* reason);
  void DumpOutput(const u8* bytes, size_t size, const XMA_CONTEXT_DATA* data);
  /**
   * Discards the MDCT overlap add tail so a freed or reinitialized context starts a new stream.
   * A flush does not clear it because the xmaframes decoder declares no flush callback.
   */
  void ResetDecoderState();

  memory::RingBuffer PrepareOutputRingBuffer(XMA_CONTEXT_DATA* data);
  int PrepareDecoder(int sample_rate, bool is_two_channel);
  void PreparePacket(u32 frame_size, u32 frame_padding);
  bool DecodePacket(AVCodecContext* av_context, const AVPacket* av_packet, AVFrame* av_frame) const;

  void StoreContextMerged(const XMA_CONTEXT_DATA& data, const XMA_CONTEXT_DATA& initial_data,
                          u8* context_ptr);

  /**
   * Converts decoded float samples to byte swapped int16, interleaving two channels.
   * Output saturates because decoder samples can exceed [-1, 1].
   *
   * @param samples The decoded channel sample pointers.
   * @param is_two_channel True when the frame has two channels.
   * @param output_buffer Receives the int16 samples.
   */
  static void ConvertFrame(const u8** samples, bool is_two_channel, u8* output_buffer);

  kernel::GuestAddressSpace* memory_ = nullptr;
  std::unique_ptr<rex::platform::Event> work_completion_event_;

  u32 id_ = 0;
  u32 guest_ptr_ = 0;
  std::mutex lock_;
  std::atomic<bool> is_allocated_ = false;
  std::atomic<bool> is_enabled_ = false;

  AVPacket* av_packet_ = nullptr;
  AVCodec* av_codec_ = nullptr;
  AVCodecContext* av_context_ = nullptr; /**< Null while no stream is open (lazy). */
  bool keeps_decoder_ = false;           /**< REX_XMA_LAZY_DECODER=0 */
  AVFrame* av_frame_ = nullptr;

  /** Holds two packets of data for split frame handling. */
  std::array<u8, size_t{kBytesPerPacketData} * 2> input_buffer_;
  /** First byte holds the bit offset */
  std::array<u8, 1 + 4096> xma_frame_;
  /** Realigned output frame built from carry_frame_ and decoded_frame_, up to two channels. */
  std::array<u8, size_t{kBytesPerFrameChannel} * 2> raw_frame_;
  /** Freshly decoded block, before start padding realignment */
  std::array<u8, size_t{kBytesPerFrameChannel} * 2> decoded_frame_;
  /** Tail of the previous decoded block, awaiting the next block padding head */
  std::array<u8, size_t{kBytesPerFrameChannel} * 2> carry_frame_;

  i32 remaining_subframe_blocks_in_output_buffer_ = 0;
  u8 current_frame_remaining_subframes_ = 0;
  /** Channels of raw_frame_ less one. The title can change is_stereo before the rest is output. */
  u8 raw_frame_is_stereo_ = 0;

  u8 loop_frame_output_limit_ = 0;
  bool loop_start_skip_pending_ = false;

  bool carry_valid_ = false;
  u8 carry_is_stereo_ = 0; /**< Channels of carry_frame_ less one */
  u8 carry_output_ = 0;    /**< Blocks of the held frame that a kick without input has output */
  bool finishes_held_frame_ = false; /**< This kick gets all of the held frame */
  /**
   * Pending limit and skip belong to the frame being assembled,
   * so they apply one decode after the frame they belong to.
   */
  u8 pending_output_limit_ = 0;
  u8 pending_start_skip_ = 0;

  const XMAOptions* options_ = nullptr;
  XMAContextStats stats_;
  XMAContextStats logged_stats_;
  /** When logged_stats_ was taken, for the decode rate. */
  std::chrono::steady_clock::time_point logged_time_{};
  /** Level and zero crossings of the decoded output's first channel, for apu.xma_stats. */
  u64 signal_samples_ = 0;
  u64 signal_zero_crossings_ = 0;
  f64 signal_sum_squares_ = 0.0;
  f32 signal_peak_ = 0.0f;
  i16 signal_last_ = 0;
  std::atomic<u32> events_logged_ = 0;
  u32 stream_sequence_ = 0;
  std::unique_ptr<apu::WavWriter> wav_;
};

}  // namespace rex::kernel
