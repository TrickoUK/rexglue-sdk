/**
 * @file        tests/unit/kernel/xma_decoder_test.cpp
 * @brief       XMA decoder worker lifetime
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "kernel/xma/context.h"
#include "kernel/xma/decoder.h"
#include <rex/kernel/heap.h>
#include <rex/logging/logger.h>
#include <rex/ppc/mmio.h>
#include <rex/kernel/title_runtime.h>

#include "../kernel/kernel_fixture.h"
#include "kernel/title_state.h"

using rex::kernel::X_STATUS;

REX_TEST_CASE("An XMA decoder destroyed without Shutdown stops its worker", "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = std::make_unique<rex::kernel::XMADecoder>(
      StateOf(fixture.GetRuntime()).GetFunctionDispatcher());
  REQUIRE(decoder->Setup() == rex::kernel::X_STATUS_SUCCESS);
  std::promise<void> destroyed;
  std::future<void> done = destroyed.get_future();
  std::thread([owned = std::move(decoder), signal = std::move(destroyed)]() mutable {
    owned.reset();
    signal.set_value();
  }).detach();
  CHECK(done.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
}

REX_TEST_CASE("An XMA decoder serves the APU block until it is destroyed", "[kernel][xma][mmio]") {
  rex::test::KernelFixture fixture;
  auto decoder = std::make_unique<rex::kernel::XMADecoder>(
      StateOf(fixture.GetRuntime()).GetFunctionDispatcher());
  REQUIRE(decoder->Setup() == rex::kernel::X_STATUS_SUCCESS);
  CHECK(rex::ppc::detail::mmio_slots[1].context == decoder.get());
  decoder.reset();
  CHECK(rex::ppc::detail::mmio_slots[1].context == nullptr);
}

namespace {

std::unique_ptr<rex::kernel::XMADecoder> MakeDecoder(rex::test::KernelFixture& fixture) {
  auto decoder = std::make_unique<rex::kernel::XMADecoder>(
      StateOf(fixture.GetRuntime()).GetFunctionDispatcher());
  REQUIRE(decoder->Setup() == rex::kernel::X_STATUS_SUCCESS);
  return decoder;
}

}  // namespace

REX_TEST_CASE("Releasing an XMA context twice leaves the released memory alone", "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  const rex::u32 context = decoder->AllocateContext();
  REQUIRE(context != 0);
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  decoder->ReleaseContext(context);
  *memory->TranslateVirtual<rex::u8*>(context) = 0x5A;
  decoder->ReleaseContext(context);
  CHECK(*memory->TranslateVirtual<rex::u8*>(context) == 0x5A);
}

REX_TEST_CASE("An XMA context call with a pointer outside the context array does nothing",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  decoder->ReleaseContext(0x1234);
  CHECK(decoder->BlockOnContext(0x1234, true));
  CHECK(decoder->BlockOnContext(0xFFFFFFFF, false));
}

REX_TEST_CASE("Two writes to the same unknown XMA register log one line", "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  rex::Logger* logger = &REX_LOGGER();
  REQUIRE(logger);
  rex::log::LogCaptureSink sink;
  auto sink_guard = logger->AddSink(sink);
  constexpr rex::u32 kUnknown = 0x601 * 4;
  decoder->WriteRegister(kUnknown, 3);
  decoder->WriteRegister(kUnknown, 3);
  decoder->WriteRegister(kUnknown + 4, 3);
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> out;
  sink.CopySince(0, out);
  std::vector<std::string> unknown;
  for (const auto& message : out) {
    if (message.category == "apu" && message.text.find("unknown register") != std::string::npos) {
      unknown.push_back(message.text);
    }
  }
  REQUIRE(unknown.size() == 2);
  CHECK(unknown[0].find("0601") != std::string::npos);
  CHECK(unknown[1].find("0602") != std::string::npos);
}

REX_TEST_CASE("Signaling an XMA context outside the context array writes no register",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  constexpr rex::u32 kEnableBase = 0x1940;
  const rex::u32 array = decoder->GetContextArrayAddress();
  std::array<rex::u32, 10> before{};
  for (rex::u32 i = 0; i < before.size(); ++i) {
    before[i] = decoder->ReadRegister(kEnableBase + i * 4);
  }
  CHECK_FALSE(decoder->SignalContext(kEnableBase, UINT32_MAX));
  CHECK_FALSE(decoder->SignalContext(kEnableBase, array - 64));
  CHECK_FALSE(decoder->SignalContext(kEnableBase, array + 320 * 64));
  for (rex::u32 i = 0; i < before.size(); ++i) {
    CHECK(decoder->ReadRegister(kEnableBase + i * 4) == before[i]);
  }
  CHECK(decoder->SignalContext(0x1A40, array + 5 * 64));
}

REX_TEST_CASE("An XMA loop end inside the packet header is no loop end", "[kernel][xma]") {
  const std::array<rex::u8, sizeof(rex::kernel::XMA_CONTEXT_DATA)> zeros{};
  rex::kernel::XMA_CONTEXT_DATA data(zeros.data());
  data.loop_count = 255;
  data.loop_start = 0;
  data.loop_end = 0;
  data.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  CHECK_FALSE(rex::kernel::XMAContext::IsAtLoopEnd(data));

  data.loop_end = rex::kernel::XMAContext::kBitsPerPacketHeader;
  CHECK(rex::kernel::XMAContext::IsAtLoopEnd(data));

  data.loop_count = 0;
  CHECK_FALSE(rex::kernel::XMAContext::IsAtLoopEnd(data));
}

namespace {

struct LoopRequest {
  rex::u32 loop_start;
  rex::u32 loop_end;
  rex::u8 loop_count;
  rex::u8 loop_subframe_end;
  rex::u8 loop_subframe_skip;
};

// Loop points as a title passes them. Each row keeps its fields apart, and the rows cover a loop
// count of 0 and 255, both ends of each subframe field and a loop end at the 26 bit limit.
constexpr std::array<LoopRequest, 3> kLoopRequests = {{
    {111095, 907281, 255, 0, 1},
    {0x0123456, 0x2ABCDEF, 0, 3, 7},
    {32, 0x3FFFFFF, 1, 2, 0},
}};

using GuestBytes = std::array<rex::u8, sizeof(rex::kernel::XMA_CONTEXT_DATA)>;

rex::u32 LoadBigEndian(const GuestBytes& bytes, std::size_t offset) {
  return (rex::u32{bytes[offset]} << 24) | (rex::u32{bytes[offset + 1]} << 16) |
         (rex::u32{bytes[offset + 2]} << 8) | rex::u32{bytes[offset + 3]};
}

void StoreBigEndian(GuestBytes& bytes, std::size_t offset, rex::u32 value) {
  bytes[offset] = static_cast<rex::u8>(value >> 24);
  bytes[offset + 1] = static_cast<rex::u8>(value >> 16);
  bytes[offset + 2] = static_cast<rex::u8>(value >> 8);
  bytes[offset + 3] = static_cast<rex::u8>(value);
}

// The 12 byte request at the start of a buffer whose other bytes are never zero, so a read that
// strays past the request picks up values no row uses.
GuestBytes RequestBytes(const LoopRequest& request) {
  GuestBytes bytes{};
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    bytes[i] = static_cast<rex::u8>(0x80 | (i * 37));
  }
  StoreBigEndian(bytes, 0, request.loop_start);
  StoreBigEndian(bytes, 4, request.loop_end);
  bytes[8] = request.loop_count;
  bytes[9] = request.loop_subframe_end;
  bytes[10] = request.loop_subframe_skip;
  return bytes;
}

// A context whose every field holds a value a store of loop data would not write. The loop subframe
// fields are set to 1 and 5, which no row uses.
GuestBytes ContextBytes() {
  GuestBytes bytes{};
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    bytes[i] = static_cast<rex::u8>(0x11 + i * 53);
  }
  const rex::u32 dword1 = LoadBigEndian(bytes, 4);
  StoreBigEndian(bytes, 4, (dword1 & ~(0x3u << 12) & ~(0x7u << 17)) | (1u << 12) | (5u << 17));
  return bytes;
}

// The context bytes with only the five loop fields replaced, packed by hand from the hardware
// layout: loop_count in bits 12-19 of dword 0, loop_subframe_end in bits 12-13 and
// loop_subframe_skip in bits 17-19 of dword 1, loop_start and loop_end in bits 0-25 of dwords 3
// and 4.
GuestBytes ExpectedContextBytes(const LoopRequest& request) {
  GuestBytes bytes = ContextBytes();
  const rex::u32 dword0 = LoadBigEndian(bytes, 0);
  StoreBigEndian(bytes, 0, (dword0 & ~(0xFFu << 12)) | (rex::u32{request.loop_count} << 12));
  const rex::u32 dword1 = LoadBigEndian(bytes, 4);
  StoreBigEndian(bytes, 4,
                 (dword1 & ~(0x3u << 12) & ~(0x7u << 17)) |
                     (rex::u32{request.loop_subframe_end} << 12) |
                     (rex::u32{request.loop_subframe_skip} << 17));
  const rex::u32 dword3 = LoadBigEndian(bytes, 12);
  StoreBigEndian(bytes, 12, (dword3 & ~0x3FFFFFFu) | request.loop_start);
  const rex::u32 dword4 = LoadBigEndian(bytes, 16);
  StoreBigEndian(bytes, 16, (dword4 & ~0x3FFFFFFu) | request.loop_end);
  return bytes;
}

GuestBytes StoreLoopData(const LoopRequest& request) {
  alignas(16) GuestBytes context = ContextBytes();
  alignas(16) const GuestBytes request_bytes = RequestBytes(request);
  rex::kernel::XMA_CONTEXT_DATA data(context.data());
  data.SetLoopData(*reinterpret_cast<const rex::kernel::XMA_LOOP_DATA*>(request_bytes.data()));
  data.Store(context.data());
  return context;
}

}  // namespace

REX_TEST_CASE("XMA loop data from the title sets the five loop fields of a context",
              "[kernel][xma]") {
  const GuestBytes before_bytes = ContextBytes();
  const rex::kernel::XMA_CONTEXT_DATA before(before_bytes.data());
  for (const LoopRequest& request : kLoopRequests) {
    CAPTURE(request.loop_start, request.loop_end, rex::u32{request.loop_count},
            rex::u32{request.loop_subframe_end}, rex::u32{request.loop_subframe_skip});
    REQUIRE(before.loop_start != request.loop_start);
    REQUIRE(before.loop_end != request.loop_end);
    REQUIRE(before.loop_count != request.loop_count);
    REQUIRE(before.loop_subframe_end != request.loop_subframe_end);
    REQUIRE(before.loop_subframe_skip != request.loop_subframe_skip);

    const GuestBytes context = StoreLoopData(request);
    const rex::kernel::XMA_CONTEXT_DATA after(context.data());
    CHECK(after.loop_start == request.loop_start);
    CHECK(after.loop_end == request.loop_end);
    CHECK(after.loop_count == request.loop_count);
    CHECK(after.loop_subframe_end == request.loop_subframe_end);
    CHECK(after.loop_subframe_skip == request.loop_subframe_skip);
  }
}

REX_TEST_CASE("XMA loop data from the title leaves every other context field alone",
              "[kernel][xma]") {
  for (const LoopRequest& request : kLoopRequests) {
    CAPTURE(request.loop_start, request.loop_end, rex::u32{request.loop_count},
            rex::u32{request.loop_subframe_end}, rex::u32{request.loop_subframe_skip});
    const GuestBytes context = StoreLoopData(request);
    const GuestBytes expected = ExpectedContextBytes(request);
    for (std::size_t i = 0; i < context.size(); ++i) {
      CAPTURE(i);
      CHECK(context[i] == expected[i]);
    }
  }
}

// Packet parsing and the stream position across packets and input buffers. The frames hold no
// audio FFmpeg accepts, so these tests check where the decoder reads next, not what it outputs.
namespace {

constexpr rex::u32 kPacketBytes = 2048;
constexpr rex::u32 kPacketBits = kPacketBytes * 8;
constexpr rex::u32 kHeaderBits = 32;
constexpr rex::u32 kKickBase = 0x0650 * 4;
constexpr rex::u32 kNoFrame = 0x7FFF;

// Writes bits MSB first, the order the XMA bitstream and BitStream use.
void PutBits(rex::u8* bytes, rex::u32 bit_offset, rex::u32 count, rex::u32 value) {
  for (rex::u32 i = 0; i < count; ++i) {
    const rex::u32 bit = (value >> (count - 1 - i)) & 1;
    const rex::u32 at = bit_offset + i;
    if (bit) {
      bytes[at / 8] |= static_cast<rex::u8>(0x80 >> (at % 8));
    } else {
      bytes[at / 8] &= static_cast<rex::u8>(~(0x80 >> (at % 8)));
    }
  }
}

// Packet header: frame count (6 bits), first frame offset past the header (15), metadata (3),
// skip count (8). Metadata 1 marks XMA2.
void PutPacketHeader(rex::u8* packet, rex::u32 frame_offset, rex::u8 skip, bool xma2 = true,
                     rex::u32 frame_count = 1) {
  PutBits(packet, 0, 6, frame_count);
  PutBits(packet, 6, 15, frame_offset);
  PutBits(packet, 21, 3, xma2 ? 1 : 0);
  PutBits(packet, 24, 8, skip);
}

// Frame: 15 bit size, then payload, the frame's last bit telling whether another frame follows.
void PutFrame(rex::u8* packet_data, rex::u32 bit_offset, rex::u32 size_bits, bool more) {
  PutBits(packet_data, bit_offset, 15, size_bits);
  PutBits(packet_data, bit_offset + size_bits - 1, 1, more ? 1 : 0);
}

struct StreamFixture {
  rex::test::KernelFixture fixture;
  std::unique_ptr<rex::kernel::XMADecoder> decoder;
  rex::kernel::GuestAddressSpace* memory = nullptr;
  rex::u32 context = 0;
  rex::u32 buffers[2] = {};
  rex::u32 output = 0;

  explicit StreamFixture(bool fixes) {
    decoder = MakeDecoder(fixture);
    rex::kernel::XMAOptions options;
    options.substream_skip = fixes;
    options.split_header = fixes;
    options.drain_frame = fixes;
    decoder->SetOptions(options);
    memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
    context = decoder->AllocateContext();
    REQUIRE(context != 0);
    for (rex::u32& buffer : buffers) {
      buffer = memory->SystemHeapAlloc(8 * kPacketBytes, 256, rex::kernel::kSystemHeapPhysical);
      REQUIRE(buffer != 0);
      std::memset(memory->TranslateVirtual<rex::u8*>(buffer), 0, 8 * kPacketBytes);
    }
    output = memory->SystemHeapAlloc(31 * 256, 256, rex::kernel::kSystemHeapPhysical);
    REQUIRE(output != 0);
  }

  rex::u8* Packet(int buffer, rex::u32 index) {
    return memory->TranslateVirtual<rex::u8*>(buffers[buffer]) + index * kPacketBytes;
  }

  // Data bits of a packet, as frames are laid out after the header.
  rex::u8* PacketData(int buffer, rex::u32 index) { return Packet(buffer, index) + 4; }

  void Start(rex::u32 packets0, rex::u32 packets1, bool valid1, rex::u32 read_offset,
             rex::u32 output_blocks = 8) {
    const std::array<rex::u8, 64> zeros{};
    rex::kernel::XMA_CONTEXT_DATA data(zeros.data());
    data.input_buffer_0_ptr = memory->GetPhysicalAddress(buffers[0]);
    data.input_buffer_0_packet_count = packets0;
    data.input_buffer_0_valid = 1;
    data.input_buffer_1_ptr = memory->GetPhysicalAddress(buffers[1]);
    data.input_buffer_1_packet_count = packets1;
    data.input_buffer_1_valid = valid1;
    data.input_buffer_read_offset = read_offset;
    data.output_buffer_ptr = memory->GetPhysicalAddress(output);
    data.output_buffer_block_count = output_blocks;
    data.output_buffer_valid = 1;
    data.subframe_decode_count = 1;
    data.sample_rate = 3;
    data.Store(memory->TranslateVirtual<rex::u8*>(context));
    const rex::u32 physical = memory->GetPhysicalAddress(context);
    REQUIRE(decoder->SignalContext(kKickBase, physical));
    decoder->BlockOnContext(context, false);
  }

  rex::kernel::XMA_CONTEXT_DATA Data() {
    return rex::kernel::XMA_CONTEXT_DATA(memory->TranslateVirtual<rex::u8*>(context));
  }
};

// Two streams interleave packet by packet. The context decodes the second stream, whose packet 1
// holds one frame and names, by its skip count of 1, packet 3 as the stream's next: packet 1 of the
// next input buffer, which the title has not filled yet.
rex::kernel::XMA_CONTEXT_DATA RunBufferBoundary(bool fixes) {
  StreamFixture f(fixes);
  PutPacketHeader(f.Packet(0, 0), 0, 1);
  PutFrame(f.PacketData(0, 0), 0, 300, false);
  PutPacketHeader(f.Packet(0, 1), 0, 1);
  PutFrame(f.PacketData(0, 1), 0, 300, false);
  f.Start(2, 2, false, kPacketBits + kHeaderBits);
  return f.Data();
}

}  // namespace

REX_TEST_CASE("A frame header cut by the packet end counts as a frame of the packet",
              "[kernel][xma]") {
  std::array<rex::u8, kPacketBytes> packet{};
  // XMA1, so no header frame count covers for the walk. Frame A leaves 10 bits, frame B starts
  // there and its size header runs into the next packet.
  PutPacketHeader(packet.data(), 0, 0, false, 0);
  const rex::u32 a_size = kPacketBits - kHeaderBits - 10;
  PutFrame(packet.data() + 4, 0, a_size, true);
  const rex::u32 b_offset = kHeaderBits + a_size;

  const auto fixed = rex::kernel::XMAContext::ParsePacketFrames(packet.data(), kHeaderBits, true);
  CHECK(fixed.frame_count == 2);
  CHECK(fixed.current_frame == 0);
  CHECK(fixed.current_frame_size == a_size);
  CHECK_FALSE(fixed.IsLastFrameInPacket());

  const auto at_b = rex::kernel::XMAContext::ParsePacketFrames(packet.data(), b_offset, true);
  CHECK(at_b.current_frame == 1);
  CHECK(at_b.current_frame_size == 0);
  CHECK(at_b.IsLastFrameInPacket());

  // The old walk stopped at frame A and took it for the packet's last.
  const auto old = rex::kernel::XMAContext::ParsePacketFrames(packet.data(), kHeaderBits, false);
  CHECK(old.frame_count == 1);
  CHECK(old.IsLastFrameInPacket());
}

REX_TEST_CASE("A multi-stream XMA context keeps its stream across the input buffer boundary",
              "[kernel][xma]") {
  const auto fixed = RunBufferBoundary(true);
  // Packet 3 of the stream is packet 1 of buffer 1. The buffer is not valid yet, so the position
  // is the start of that packet, and buffer 0 is done.
  CHECK(fixed.current_buffer == 1);
  CHECK(fixed.input_buffer_0_valid == 0);
  CHECK(fixed.input_buffer_read_offset == kPacketBits + kHeaderBits);

  // The old walk went to packet 0 of the next buffer, the first stream's packet.
  const auto old = RunBufferBoundary(false);
  CHECK(old.current_buffer == 1);
  CHECK(old.input_buffer_read_offset == kHeaderBits);
}

REX_TEST_CASE("A multi-stream XMA context follows the skip count of a packet with no frame start",
              "[kernel][xma]") {
  for (const bool fixes : {true, false}) {
    INFO("fixes " << fixes);
    StreamFixture f(fixes);
    // The context's stream: packet 1 (a frame, skip 1), packet 3 (no frame start, skip 1),
    // packet 5 (a frame split into packet 7, which is past the buffer). The other stream: packets
    // 0, 2, 4 and 6, packet 4 naming packet 7 next.
    for (const rex::u32 other : {0u, 2u, 4u, 6u}) {
      PutPacketHeader(f.Packet(0, other), 0, other == 4 ? 2 : 1);
      PutFrame(f.PacketData(0, other), 0, 300, false);
    }
    PutPacketHeader(f.Packet(0, 1), 0, 1);
    PutFrame(f.PacketData(0, 1), 0, 300, false);
    PutPacketHeader(f.Packet(0, 3), kNoFrame, 1, true, 0);
    constexpr rex::u32 kSplitStart = 16000;
    PutPacketHeader(f.Packet(0, 5), kSplitStart, 1);
    PutBits(f.PacketData(0, 5), kSplitStart, 15, 1000);
    f.Start(6, 6, false, kPacketBits + kHeaderBits);
    const auto data = f.Data();
    if (fixes) {
      // The split frame in packet 5 waits for the next buffer.
      CHECK(data.current_buffer == 0);
      CHECK(data.error_status == 4);
      CHECK(data.input_buffer_read_offset == 5 * kPacketBits + kHeaderBits + kSplitStart);
    } else {
      // The old walk stepped from packet 3 onto the other stream's packet 4 and followed it.
      CHECK(data.current_buffer == 1);
      CHECK(data.input_buffer_read_offset == kHeaderBits);
    }
  }
}

REX_TEST_CASE("An XMA kick that runs out of input outputs the rest of its frame",
              "[kernel][xma]") {
  for (const bool fixes : {true, false}) {
    INFO("fixes " << fixes);
    StreamFixture f(fixes);
    // One packet of three zero frames, which FFmpeg decodes to silence. The SDK outputs a frame
    // one decode late (start padding realignment), so frames 1 and 2 give 4 blocks each in mono.
    PutPacketHeader(f.Packet(0, 0), 0, 0, true, 3);
    for (rex::u32 i = 0; i < 3; ++i) {
      PutFrame(f.PacketData(0, 0), i * 2000, 2000, i < 2);
    }
    f.Start(1, 0, false, kHeaderBits, 16);
    const auto data = f.Data();
    CHECK(data.input_buffer_0_valid == 0);
    // With one subframe a pass, the pass that consumes the packet writes 1 of frame 2's 4 blocks.
    // The old loop stopped there.
    CHECK(data.output_buffer_write_offset == (fixes ? 8u : 5u));
  }
}
