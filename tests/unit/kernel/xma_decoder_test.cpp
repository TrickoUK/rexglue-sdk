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

#include <algorithm>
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

#include "../../scoped_env.h"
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

namespace {

rex::u32 AllocPhysicalZero(rex::kernel::GuestAddressSpace* memory, rex::u32 size) {
  auto* heap = memory->LookupHeapByType(true, 4096);
  REQUIRE(heap != nullptr);
  rex::u32 guest_addr = 0;
  REQUIRE(heap->Alloc(
      size, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &guest_addr));
  std::memset(memory->TranslateVirtual(guest_addr), 0, size);
  return guest_addr;
}

void WriteBits(rex::u8* buf, rex::u32 bit_offset, rex::u32 value, rex::u32 width) {
  for (rex::u32 i = 0; i < width; ++i) {
    const rex::u32 pos = bit_offset + i;
    const rex::u8 bit = static_cast<rex::u8>((value >> (width - 1 - i)) & 1u);
    if (bit) {
      buf[pos >> 3] |= static_cast<rex::u8>(1u << (7u - (pos & 7u)));
    } else {
      buf[pos >> 3] &= static_cast<rex::u8>(~(1u << (7u - (pos & 7u))));
    }
  }
}

// Smallest frame the mono decoder accepts, zero except its length field and more frames bit.
constexpr rex::u32 kSilentFrameBits = 31;

void WriteSilentFrames(rex::u8* packet, rex::u32 count) {
  for (rex::u32 i = 0; i < count; ++i) {
    const rex::u32 offset = rex::kernel::XMAContext::kBitsPerPacketHeader + i * kSilentFrameBits;
    WriteBits(packet, offset, kSilentFrameBits, rex::kernel::XMAContext::kBitsPerFrameHeader);
    WriteBits(packet, offset + kSilentFrameBits - 1, i + 1 < count ? 1 : 0, 1);
  }
}

}  // namespace

REX_TEST_CASE("XMAContext::Work advances past an XMA1 frame whose 15-bit header spans two packets",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, 2 * rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  auto* pkt0 = memory->TranslateVirtual<rex::u8*>(in_addr);
  auto* pkt1 = pkt0 + rex::kernel::XMAContext::kBytesPerPacket;

  // XMA1 packets (metadata == 0):
  // Packet 0: first_frame_offset = 32 (header offset field = 0), skip_count = 0.
  // Place two frames in packet 0 so frame_count == 2 and the 3rd frame starts at bit 16376
  // (8 bits remaining < kBitsPerFrameHeader=15, so its 15-bit header spans into packet 1).
  pkt0[0] = 0x08;  // XMA1 seq=0, offset=0
  pkt0[1] = 0x00;
  pkt0[2] = 0x00;  // metadata = 0 (XMA1)
  pkt0[3] = 0x00;  // skip_count = 0

  // Frame 0: offset 32, size 8172 bits -> ends at 8204, trailing more-frames bit = 1.
  WriteBits(pkt0, 32, 8172, 15);
  WriteBits(pkt0, 32 + 8172 - 1, 1, 1);

  // Frame 1: offset 8204, size 8172 bits -> ends at 16376 (8 bits left in packet 0), more = 1.
  WriteBits(pkt0, 8204, 8172, 15);
  WriteBits(pkt0, 8204 + 8172 - 1, 1, 1);

  // Frame 2 (split header): starts at bit 16376 in pkt0, size = 128 bits (8 bits in pkt0, 120 in
  // pkt1). Top 8 bits of 15-bit value 128 (0b0000000_10000000) -> 0b00000001 at pkt0[2047];
  // bottom 7 bits (0b0000000) at pkt1 bits 32..38.
  WriteBits(pkt0, 16376, 128 >> 7, 8);

  // Packet 1: first_frame_offset = 32 + 120 = 152 (offset field = 120), metadata = 0 (XMA1).
  const rex::u32 pkt1_off = 120;
  pkt1[0] = static_cast<rex::u8>(0x18 | ((pkt1_off >> 13) & 0x03));
  pkt1[1] = static_cast<rex::u8>((pkt1_off >> 5) & 0xFF);
  pkt1[2] = static_cast<rex::u8>((pkt1_off & 0x1F) << 3);  // metadata = 0 (XMA1)
  pkt1[3] = 0x00;
  WriteBits(pkt1, 32, 128 & 0x7F, 7);
  // End-of-stream marker at packet 1's first_frame_offset (152): 0x7FFF.
  WriteBits(pkt1, 32 + pkt1_off, 0x7FFF, 15);

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 2;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = 16376;  // right on the split-header frame in packet 0
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 8;
  init.output_buffer_read_offset = 0;
  init.output_buffer_write_offset = 0;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 3;  // 48 kHz
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  // Must have advanced out of packet 0 into packet 1 and consumed buffer 0 (hitting packet 1's
  // 0x7FFF end marker and swapping input buffers) rather than wrapping back into packet 0.
  CHECK(after.input_buffer_0_valid == 0);
  CHECK(after.current_buffer == 1);
  CHECK(after.error_status == 0);
}

REX_TEST_CASE("XMAContext::Work visits a trailing XMA1 split-header frame after the prior frame",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, 2 * rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  auto* pkt0 = memory->TranslateVirtual<rex::u8*>(in_addr);
  auto* pkt1 = pkt0 + rex::kernel::XMAContext::kBytesPerPacket;

  pkt0[0] = 0x08;  // XMA1 seq=0, offset=0
  pkt0[1] = 0x00;
  pkt0[2] = 0x00;  // metadata = 0 (XMA1)
  pkt0[3] = 0x00;

  // Frame 0: offset 32, size 8172 -> ends at 8204, more = 1.
  WriteBits(pkt0, 32, 8172, 15);
  WriteBits(pkt0, 32 + 8172 - 1, 1, 1);

  // Frame 1: offset 8204, size 8172 -> ends at 16376 (8 bits remaining), more = 1.
  WriteBits(pkt0, 8204, 8172, 15);
  WriteBits(pkt0, 8204 + 8172 - 1, 1, 1);

  // Frame 2 (split header at bit 16376): 0x7FFF split across pkt0 (8 bits) and pkt1 (7 bits),
  // which causes Decode() to set error_status = 4 when reached.
  WriteBits(pkt0, 16376, 0xFF, 8);
  pkt1[0] = 0x18;
  pkt1[1] = 0x00;
  pkt1[2] = 0x00;
  pkt1[3] = 0xFF;  // skip packet 1 if Frame 1 wrongly jumped straight past Frame 2
  WriteBits(pkt1, 32, 0x7F, 7);

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  auto run_from_frame1 = [&]() {
    rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
    init.input_buffer_0_ptr = in_phys;
    init.input_buffer_0_packet_count = 2;
    init.input_buffer_0_valid = 1;
    init.input_buffer_read_offset = 8204;  // Frame 1 (immediately preceding the split-header frame)
    init.output_buffer_ptr = out_phys;
    init.output_buffer_block_count = 8;
    init.output_buffer_read_offset = 0;
    init.output_buffer_write_offset = 0;
    init.output_buffer_valid = 1;
    init.subframe_decode_count = 1;
    init.sample_rate = 3;
    init.is_stereo = 0;
    init.current_buffer = 0;
    init.error_status = 0;
    init.Store(memory->TranslateVirtual(ctx_addr));

    ctx->Enable();
    REQUIRE(ctx->Work());
    return rex::kernel::XMA_CONTEXT_DATA(memory->TranslateVirtual(ctx_addr));
  };

  // With Frame 1's more-frames bit = 1, Decode() must advance to Frame 2 at bit 16376.
  const rex::kernel::XMA_CONTEXT_DATA visited = run_from_frame1();
  CHECK(visited.input_buffer_read_offset == 16376);
  CHECK(visited.error_status == 4);

  // With Frame 1's more-frames bit = 0, trailing bits are padding, not a split-header frame.
  WriteBits(pkt0, 8204 + 8172 - 1, 0, 1);
  const rex::kernel::XMA_CONTEXT_DATA skipped_padding = run_from_frame1();
  CHECK(skipped_padding.input_buffer_0_valid == 0);
  CHECK(skipped_padding.current_buffer == 1);
  CHECK(skipped_padding.error_status == 0);
}

REX_TEST_CASE("XMAInitializeContext preserves non-zero input_buffer_read_offset", "[kernel]") {
  rex::test::KernelFixture fixture;
  auto& state = StateOf(fixture.GetRuntime());
  REQUIRE(state.AttachSystems(nullptr, nullptr, nullptr, nullptr, nullptr, rex::VideoMode{}));
  auto* memory = state.GetAddressSpace();
  constexpr rex::u32 kStream2Offset = (2u << 14) + 32u;

  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const rex::u32 ctx_out = c.Alloc(4);
    REQUIRE(c.Kernel("XMACreateContext", {ctx_out}) == rex::kernel::X_STATUS_SUCCESS);
    const rex::u32 ctx_addr = c.Load32(ctx_out);
    REQUIRE(ctx_addr != 0);

    const rex::u32 in_buf = AllocPhysicalZero(memory, 2048 * 4);
    const rex::u32 out_buf = AllocPhysicalZero(memory, 2048);

    // XMA_CONTEXT_INIT: 56 bytes big-endian (see xboxkrnl_audio_xma.cpp).
    const rex::u32 init_addr = c.Alloc(56);
    c.Store32(init_addr + 0, in_buf);           // input_buffer_0_ptr
    c.Store32(init_addr + 4, 4);                // input_buffer_0_packet_count
    c.Store32(init_addr + 8, 0);                // input_buffer_1_ptr
    c.Store32(init_addr + 12, 0);               // input_buffer_1_packet_count
    c.Store32(init_addr + 16, kStream2Offset);  // input_buffer_read_offset
    c.Store32(init_addr + 20, out_buf);         // output_buffer_ptr
    c.Store32(init_addr + 24, 8);               // output_buffer_block_count
    c.Store32(init_addr + 28, 0);               // work_buffer_ptr
    c.Store32(init_addr + 32, 1);               // subframe_decode_count
    c.Store32(init_addr + 36, 1);               // channel_count
    c.Store32(init_addr + 40, 3);               // sample_rate (48 kHz)

    REQUIRE(c.Kernel("XMAInitializeContext", {ctx_addr, init_addr}) == 0);

    const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
    CHECK(after.input_buffer_read_offset == kStream2Offset);
    CHECK(after.output_buffer_block_count == 8);

    c.Kernel("XMAReleaseContext", {ctx_addr});
  });
}

REX_TEST_CASE("XMAContext::Work drains remaining subframes after input buffers become invalid",
              "[kernel]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in_addr), 3);

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 3;
  init.output_buffer_padding = 1;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  rex::kernel::XMA_CONTEXT_DATA pending(memory->TranslateVirtual(ctx_addr));
  REQUIRE(pending.output_buffer_write_offset == 2);
  REQUIRE(pending.output_buffer_valid == 1);
  REQUIRE(pending.input_buffer_0_valid == 1);

  pending.input_buffer_0_valid = 0;
  pending.input_buffer_1_valid = 0;
  pending.output_buffer_read_offset = 2;
  pending.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.output_buffer_write_offset == 1);
  CHECK(after.output_buffer_valid == 1);
}

namespace {

// A kick of the title as the context stands.
void KickAgain(StreamFixture& f) {
  REQUIRE(f.decoder->SignalContext(kKickBase, f.memory->GetPhysicalAddress(f.context)));
  f.decoder->BlockOnContext(f.context, false);
}

}  // namespace

REX_TEST_CASE("An XMA kick without input outputs the last frame of the stream", "[kernel][xma]") {
  StreamFixture f(true);
  PutPacketHeader(f.Packet(0, 0), 0, 0, true, 3);
  for (rex::u32 i = 0; i < 3; ++i) {
    PutFrame(f.PacketData(0, 0), i * 2000, 2000, i < 2);
  }
  auto* guest = f.memory->TranslateVirtual<rex::u8*>(f.context);

  SECTION("with room for all of it") {
    f.Start(1, 0, false, kHeaderBits, 16);
    REQUIRE(f.Data().input_buffer_0_valid == 0);
    CHECK(f.Data().output_buffer_write_offset == 8);
    KickAgain(f);
    CHECK(f.Data().output_buffer_write_offset == 10);  // Complete without a next frame.
    KickAgain(f);
    CHECK(f.Data().output_buffer_write_offset == 12);
    KickAgain(f);
    CHECK(f.Data().output_buffer_write_offset == 12);
  }
  SECTION("when the title reads the output in between") {
    f.Start(1, 0, false, kHeaderBits, 11);
    REQUIRE(f.Data().output_buffer_write_offset == 8);
    rex::kernel::XMA_CONTEXT_DATA data = f.Data();
    data.output_buffer_read_offset = 8;
    data.Store(guest);
    KickAgain(f);
    KickAgain(f);
    CHECK(f.Data().output_buffer_write_offset == 1);
  }
  SECTION("when the title took the input buffers away") {
    f.Start(1, 0, false, kHeaderBits, 16);
    rex::kernel::XMA_CONTEXT_DATA data = f.Data();
    data.input_buffer_0_packet_count = 0;
    data.Store(guest);
    for (int i = 0; i < 6; ++i) {
      KickAgain(f);
    }
    CHECK(f.Data().output_buffer_write_offset == 12);
  }
  const auto in_two_kicks = [&](bool packets) {
    f.Start(1, 0, false, kHeaderBits, 10);
    REQUIRE(f.Data().output_buffer_write_offset == 8);
    rex::kernel::XMA_CONTEXT_DATA data = f.Data();
    if (!packets) {
      data.input_buffer_0_packet_count = 0;
      data.subframe_decode_count = 4;
      data.Store(guest);
    }
    KickAgain(f);
    data = f.Data();
    CHECK(data.output_buffer_write_offset == 0);
    CHECK(data.output_buffer_valid == 0);  // Full.
    data.output_buffer_valid = 1;          // The title has read it all.
    data.Store(guest);
    KickAgain(f);
    CHECK(f.Data().output_buffer_write_offset == 2);
  };
  SECTION("in two kicks in a row, with room for a part at a time") { in_two_kicks(true); }
  SECTION("in two kicks in a row, without packets") { in_two_kicks(false); }
  SECTION("never over output that the title has not read") {
    f.Start(1, 0, false, kHeaderBits, 11);
    REQUIRE(f.Data().output_buffer_write_offset == 8);
    auto* output = f.memory->TranslatePhysical<rex::u8*>(f.Data().output_buffer_ptr);
    const std::vector<rex::u8> unread(output, output + 8 * 256);
    rex::kernel::XMA_CONTEXT_DATA data = f.Data();
    data.input_buffer_0_packet_count = 0;
    data.subframe_decode_count = 4;
    data.Store(guest);
    for (int i = 0; i < 6; ++i) {
      KickAgain(f);
    }
    CHECK(f.Data().output_buffer_write_offset == 10);
    CHECK(std::ranges::equal(unread, std::span(output, unread.size())));
  }
}

REX_TEST_CASE("An XMA loop of one frame that ends early fills the output in one kick", "[kernel][xma]") {
  StreamFixture f(true);
  PutPacketHeader(f.Packet(0, 0), 0, 0, true, 3);
  for (rex::u32 i = 0; i < 3; ++i) {
    PutFrame(f.PacketData(0, 0), i * 2000, 2000, i < 2);
  }
  f.Start(1, 0, false, kHeaderBits, 4);
  rex::kernel::XMA_CONTEXT_DATA data = f.Data();
  data.input_buffer_0_valid = 1;
  data.current_buffer = 0;
  data.input_buffer_read_offset = kHeaderBits;
  data.loop_start = kHeaderBits;
  data.loop_end = kHeaderBits;
  data.loop_count = 255;
  data.loop_subframe_end = 2;  // 3 of the 4 blocks.
  data.subframe_decode_count = 4;
  data.output_buffer_block_count = 16;
  data.output_buffer_read_offset = 0;
  data.output_buffer_write_offset = 0;
  data.output_buffer_valid = 1;
  data.Store(f.memory->TranslateVirtual<rex::u8*>(f.context));
  KickAgain(f);  // The frames before the loop.
  data = f.Data();
  data.output_buffer_read_offset = data.output_buffer_write_offset;
  data.Store(f.memory->TranslateVirtual<rex::u8*>(f.context));
  const rex::u32 begin = data.output_buffer_write_offset;
  KickAgain(f);
  const rex::u32 blocks = (f.Data().output_buffer_write_offset + 16 - begin) % 16;
  CHECK(blocks == 15);  // Frames of 3 blocks while there is room for 4.
}

REX_TEST_CASE("XMAContext::Work keeps output_buffer_valid set when zero blocks are written",
              "[kernel]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  // A packet with skip_count 0xFF holds no decodable frame.
  auto* pkt = memory->TranslateVirtual<rex::u8*>(in_addr);
  pkt[3] = 0xFF;

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 8;
  init.output_buffer_read_offset = 0;
  init.output_buffer_write_offset = 0;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.output_buffer_write_offset == 0);
  CHECK(after.output_buffer_valid == 1);
}

REX_TEST_CASE("XMAContext::Work clears output_buffer_valid when writes fill and wrap the ring",
              "[kernel]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 1024);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in_addr), 3);

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 4;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.input_buffer_read_offset ==
        rex::kernel::XMAContext::kBitsPerPacketHeader + 2 * kSilentFrameBits);
  CHECK(after.output_buffer_write_offset == 0);
  CHECK(after.output_buffer_valid == 0);
}

namespace {

rex::u32 WorkWithReadOffsetAtBufferEnd(rex::kernel::GuestAddressSpace* memory,
                                       bool second_buffer_valid) {
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in0_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 in1_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 in0_phys = memory->GetPhysicalAddress(in0_addr);
  const rex::u32 in1_phys = memory->GetPhysicalAddress(in1_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in0_phys != UINT32_MAX);
  REQUIRE(in1_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in1_addr), 3);

  auto ctx = std::make_shared<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in0_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_1_ptr = in1_phys;
  init.input_buffer_1_packet_count = 1;
  init.input_buffer_1_valid = second_buffer_valid ? 1 : 0;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacket;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 3;
  init.output_buffer_padding = 1;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  auto finished = std::make_shared<std::promise<void>>();
  std::future<void> done = finished->get_future();
  std::thread([ctx, finished] {
    ctx->Work();
    finished->set_value();
  }).detach();

  if (done.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
    return 0;
  }
  return ctx_addr;
}

}  // namespace

REX_TEST_CASE("XMAContext::Work ends an input buffer whose read offset is at its end", "[kernel]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();

  const rex::u32 ctx_addr = WorkWithReadOffsetAtBufferEnd(memory, false);
  REQUIRE(ctx_addr != 0);
  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.input_buffer_0_valid == 0);
  CHECK(after.input_buffer_1_valid == 0);
  CHECK(after.current_buffer == 1);
  CHECK(after.input_buffer_read_offset == rex::kernel::XMAContext::kBitsPerPacketHeader);
  CHECK(after.output_buffer_write_offset == 0);
}

REX_TEST_CASE("XMAContext::Work continues in the second input buffer after the first one ends",
              "[kernel]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();

  const rex::u32 ctx_addr = WorkWithReadOffsetAtBufferEnd(memory, true);
  REQUIRE(ctx_addr != 0);
  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.input_buffer_0_valid == 0);
  CHECK(after.input_buffer_1_valid == 1);
  CHECK(after.current_buffer == 1);
  CHECK(after.output_buffer_write_offset == 2);
}

namespace {

/** A context with one input buffer of up to two packets, and an output ring. */
struct SingleBuffer {
  explicit SingleBuffer(rex::u32 packets)
      : memory(StateOf(fixture.GetRuntime()).GetAddressSpace()),
        context(AllocPhysicalZero(memory, 64)),
        input(AllocPhysicalZero(memory, packets * rex::kernel::XMAContext::kBytesPerPacket)),
        output(AllocPhysicalZero(memory, 4096)),
        init(memory->TranslateVirtual(context)) {
    REQUIRE(decoder.Setup(0, memory, context) == 0);
    decoder.SetAllocated(true);
    init.input_buffer_0_ptr = memory->GetPhysicalAddress(input);
    init.input_buffer_0_packet_count = packets;
    init.input_buffer_0_valid = 1;
    init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
    init.output_buffer_ptr = memory->GetPhysicalAddress(output);
    init.output_buffer_block_count = 8;
    init.output_buffer_valid = 1;
    init.subframe_decode_count = 1;
    init.sample_rate = 3;
  }

  rex::u8* Input() const { return memory->TranslateVirtual<rex::u8*>(input); }
  rex::u8* Output() const { return memory->TranslateVirtual<rex::u8*>(output); }

  rex::kernel::XMA_CONTEXT_DATA Kick() {
    init.Store(memory->TranslateVirtual(context));
    decoder.Enable();
    REQUIRE(decoder.Work());
    return rex::kernel::XMA_CONTEXT_DATA(memory->TranslateVirtual(context));
  }

  rex::test::KernelFixture fixture;
  rex::kernel::GuestAddressSpace* memory;
  rex::u32 context;
  rex::u32 input;
  rex::u32 output;
  rex::kernel::XMAContext decoder;
  rex::kernel::XMA_CONTEXT_DATA init;
};

}  // namespace

REX_TEST_CASE("An XMA frame smaller than its own header ends the input like an empty one",
              "[kernel][xma]") {
  for (rex::u32 size = 0; size < rex::kernel::XMAContext::kBitsPerFrameHeader; ++size) {
    INFO(size);
    SingleBuffer run(1);
    // Three bits into a byte, so the copy of the frame starts inside one.
    const rex::u32 offset = rex::kernel::XMAContext::kBitsPerPacketHeader + 3;
    WriteBits(run.Input(), offset, size, rex::kernel::XMAContext::kBitsPerFrameHeader);
    run.init.input_buffer_read_offset = offset;
    const rex::kernel::XMA_CONTEXT_DATA after = run.Kick();
    CHECK(after.input_buffer_0_valid == 0);
    CHECK(after.output_buffer_write_offset == 0);
    const auto info = rex::kernel::XMAContext::ParsePacketFrames(run.Input(), offset, true);
    CHECK(info.frame_count == 0);
  }
}

REX_TEST_CASE("An XMA kick with an output offset outside the buffer writes nothing",
              "[kernel][xma]") {
  for (const bool write_side : {true, false}) {
    INFO(write_side);
    SingleBuffer run(1);
    WriteSilentFrames(run.Input(), 3);
    constexpr std::size_t kBytes = 4096;
    std::memset(run.Output(), 0x5A, kBytes);
    run.init.output_buffer_block_count = 2;
    run.init.output_buffer_write_offset = write_side ? 9 : 0;
    run.init.output_buffer_read_offset = write_side ? 0 : 9;
    const rex::kernel::XMA_CONTEXT_DATA after = run.Kick();
    CHECK(after.output_buffer_write_offset == run.init.output_buffer_write_offset);
    CHECK(after.input_buffer_0_valid == 1);
    const std::vector<rex::u8> output(run.Output(), run.Output() + kBytes);
    CHECK(output == std::vector<rex::u8>(kBytes, 0x5A));
  }
}

REX_TEST_CASE("An XMA frame keeps its channels when the title changes them before its last output",
              "[kernel][xma]") {
  using rex::kernel::XMAContext;
  SingleBuffer run(2);
  // Two stereo frames of silence. The second is long and ends in set bits, which stay in the
  // decoder's copy of the frame, the memory in front of its output.
  constexpr rex::u32 kShortFrame = 128;
  constexpr rex::u32 kLongFrame = 32560;
  constexpr rex::u32 kSetBits = 8000;
  constexpr rex::u32 kPacketDataBits = XMAContext::kBytesPerPacketData * 8;
  // Writes at a position in the data of the packets, which their headers interrupt.
  const auto put = [&](rex::u32 position, rex::u32 value, rex::u32 width) {
    WriteBits(run.Input() + position / kPacketDataBits * XMAContext::kBytesPerPacket,
              XMAContext::kBitsPerPacketHeader + position % kPacketDataBits, value, width);
  };
  // The bit after the size says that both channels have the same subframes.
  put(0, kShortFrame << 1 | 1, XMAContext::kBitsPerFrameHeader + 1);
  put(kShortFrame - 1, 1, 1);
  put(kShortFrame, kLongFrame << 1 | 1, XMAContext::kBitsPerFrameHeader + 1);
  for (rex::u32 i = 2; i < kSetBits; ++i) {
    put(kShortFrame + kLongFrame - i, 1, 1);
  }
  run.init.is_stereo = 1;
  run.init.output_buffer_block_count = 2;
  rex::kernel::XMA_CONTEXT_DATA after = run.Kick();
  REQUIRE(after.output_buffer_valid == 0);

  // Two of the eight blocks are out. The title goes on in mono with the rest of the frame.
  run.init = after;
  run.init.is_stereo = 0;
  run.init.output_buffer_valid = 1;
  std::memset(run.Output(), 0x5A, 4096);
  after = run.Kick();
  const std::vector<rex::u8> output(run.Output(), run.Output() + 512);
  CHECK(output == std::vector<rex::u8>(512, 0));
}

namespace {

constexpr rex::u32 kClearBase = 0x06A0 * 4;

// Made-up noise bits as the frames of one packet. Few seeds give frames FFmpeg decodes to sound,
// so the tests name theirs and check that there is sound.
void PutNoisePacket(rex::u8* packet, rex::u32 seed, rex::u32 frame_count, rex::u8 skip,
                    bool stereo) {
  constexpr rex::u32 kFrameBits = 2000;
  PutPacketHeader(packet, 0, skip, true, frame_count);
  for (rex::u32 bit = 0; bit < frame_count * kFrameBits; ++bit) {
    seed = seed * 1664525 + 1013904223;
    PutBits(packet + 4, bit, 1, seed >> 31);
  }
  for (rex::u32 i = 0; i < frame_count; ++i) {
    PutFrame(packet + 4, i * kFrameBits, kFrameBits, i + 1 < frame_count);
    // Frame header: one subframe (stereo: the same in both channels), no gain, no start or end skip.
    PutBits(packet + 4, i * kFrameBits + 15, stereo ? 12 : 11, stereo ? 0x800 : 0);
  }
}

// A stream of input buffer 0 for one context, and the output buffer of that context.
struct Voice {
  rex::u32 context = 0;
  rex::u32 output = 0;
  rex::u32 first_packet = 0;
  bool stereo = false;
};

constexpr rex::u32 kVoiceBlocks = 28;

Voice MakeVoice(StreamFixture& f, rex::u32 first_packet, bool stereo) {
  Voice voice{f.decoder->AllocateContext(),
              f.memory->SystemHeapAlloc(kVoiceBlocks * 256, 256, rex::kernel::kSystemHeapPhysical),
              first_packet, stereo};
  REQUIRE(voice.context != 0);
  REQUIRE(voice.output != 0);
  return voice;
}

std::vector<rex::u8> Play(StreamFixture& f, const Voice& voice, rex::u32 packets) {
  auto* output = f.memory->TranslateVirtual<rex::u8*>(voice.output);
  std::memset(output, 0, kVoiceBlocks * 256);
  const std::array<rex::u8, 64> zeros{};
  rex::kernel::XMA_CONTEXT_DATA data(zeros.data());
  data.input_buffer_0_ptr = f.memory->GetPhysicalAddress(f.buffers[0]);
  data.input_buffer_0_packet_count = packets;
  data.input_buffer_0_valid = 1;
  data.input_buffer_1_ptr = f.memory->GetPhysicalAddress(f.buffers[1]);
  data.input_buffer_1_packet_count = packets;  // Not valid yet, GoOn fills it.
  data.input_buffer_read_offset = voice.first_packet * kPacketBits + kHeaderBits;
  data.output_buffer_ptr = f.memory->GetPhysicalAddress(voice.output);
  data.output_buffer_block_count = kVoiceBlocks;
  data.output_buffer_valid = 1;
  data.subframe_decode_count = 1;
  data.sample_rate = 3;
  data.is_stereo = voice.stereo;
  data.Store(f.memory->TranslateVirtual<rex::u8*>(voice.context));
  REQUIRE(f.decoder->SignalContext(kKickBase, f.memory->GetPhysicalAddress(voice.context)));
  f.decoder->BlockOnContext(voice.context, false);
  return {output, output + kVoiceBlocks * 256};
}

// Goes on with a stream whose packets end in input buffer 0: the title fills input buffer 1.
std::vector<rex::u8> GoOn(StreamFixture& f, const Voice& voice) {
  auto* guest = f.memory->TranslateVirtual<rex::u8*>(voice.context);
  rex::kernel::XMA_CONTEXT_DATA data(guest);
  REQUIRE(data.current_buffer == 1);
  data.input_buffer_1_valid = 1;
  data.output_buffer_valid = 1;
  data.Store(guest);
  REQUIRE(f.decoder->SignalContext(kKickBase, f.memory->GetPhysicalAddress(voice.context)));
  f.decoder->BlockOnContext(voice.context, false);
  const auto* output = f.memory->TranslateVirtual<rex::u8*>(voice.output);
  return {output, output + kVoiceBlocks * 256};
}

void Clear(StreamFixture& f, const Voice& voice) {
  REQUIRE(f.decoder->SignalContext(kClearBase, f.memory->GetPhysicalAddress(voice.context)));
}

}  // namespace

REX_TEST_CASE("An XMA context has a decoder only while a stream uses it", "[kernel][xma]") {
  for (const bool lazy : {true, false}) {
    INFO("lazy " << lazy);
    rex::test::ScopedEnv env("REX_XMA_LAZY_DECODER", lazy ? "1" : "0");
    StreamFixture f(true);
    const Voice voice = MakeVoice(f, 0, false);
    PutNoisePacket(f.Packet(0, 0), 32, 2, 0, false);
    const rex::u32 idle = f.decoder->CountDecoders();
    CHECK((lazy ? idle == 0 : idle > 1));

    Play(f, voice, 1);
    CHECK(f.decoder->CountDecoders() == (lazy ? 1 : idle));
    Clear(f, voice);
    CHECK(f.decoder->CountDecoders() == idle);
    Clear(f, voice);
    CHECK(f.decoder->CountDecoders() == idle);

    Play(f, voice, 1);
    CHECK(f.decoder->CountDecoders() == (lazy ? 1 : idle));
    f.decoder->ReleaseContext(voice.context);
    CHECK(f.decoder->CountDecoders() == idle);
  }
}

REX_TEST_CASE("An XMA kick for room between two input buffers leaves no gap", "[kernel][xma]") {
  for (const bool stereo : {false, true}) {
    INFO("stereo " << stereo);
    std::array<std::vector<rex::u8>, 2> sound;
    for (const bool kicks : {false, true}) {
      StreamFixture f(true);
      const Voice voice = MakeVoice(f, 0, stereo);
      PutNoisePacket(f.Packet(0, 0), stereo ? 1594 : 32, 2, 0, stereo);
      PutNoisePacket(f.Packet(1, 0), stereo ? 1594 + 1000000 : 32, 2, 0, stereo);
      Play(f, voice, 1);
      if (kicks) {
        REQUIRE(f.decoder->SignalContext(kKickBase, f.memory->GetPhysicalAddress(voice.context)));
        f.decoder->BlockOnContext(voice.context, false);
      }
      sound[kicks ? 1 : 0] = GoOn(f, voice);
    }
    CHECK(std::ranges::any_of(sound[0], [](rex::u8 b) { return b != 0; }));
    const auto first = std::ranges::mismatch(sound[0], sound[1]).in1 - sound[0].begin();
    CHECK(first == static_cast<std::ptrdiff_t>(sound[0].size()));  // The first byte that differs.
  }
}

// A 5.1 stream is three stereo contexts, each on every third packet of the same input buffer.
REX_TEST_CASE("XMA streams sound the same after a restart and with a decoder kept per context",
              "[kernel][xma]") {
  constexpr rex::u32 kPairs = 3;
  constexpr std::array<rex::u32, kPairs> kStereoSeeds{1594, 1833, 4518};
  constexpr rex::u32 kMonoSeed = 32;
  std::array<std::vector<std::vector<rex::u8>>, 2> sound;
  for (const bool lazy : {true, false}) {
    INFO("lazy " << lazy);
    rex::test::ScopedEnv env("REX_XMA_LAZY_DECODER", lazy ? "1" : "0");
    StreamFixture f(true);
    std::vector<Voice> pairs;
    for (rex::u32 i = 0; i < kPairs; ++i) {
      pairs.push_back(MakeVoice(f, i, true));
    }
    std::vector<std::vector<rex::u8>>& out = sound[lazy ? 1 : 0];

    const auto play_surround = [&] {
      for (rex::u32 i = 0; i < kPairs; ++i) {
        PutNoisePacket(f.Packet(0, i), kStereoSeeds[i], 2, kPairs - 1, true);
        PutNoisePacket(f.Packet(0, i + kPairs), kStereoSeeds[i] + 1000000, 2, kPairs - 1, true);
      }
      for (const Voice& pair : pairs) {
        out.push_back(Play(f, pair, 2 * kPairs));
        // Three frames of 8 blocks: the fourth waits for the next one (start padding).
        CHECK(std::ranges::count_if(out.back(), [](rex::u8 b) { return b != 0; }) > 12 * 256);
        CHECK(std::ranges::all_of(out.back().begin() + 24 * 256, out.back().end(),
                                  [](rex::u8 b) { return b == 0; }));
      }
    };
    play_surround();
    for (const Voice& pair : pairs) {
      Clear(f, pair);
    }
    play_surround();
    for (rex::u32 i = 0; i < kPairs; ++i) {
      INFO("pair " << i);
      CHECK(out[i] == out[kPairs + i]);
    }
    CHECK(out[0] != out[1]);
    CHECK(out[1] != out[2]);

    // The same streams in two kicks each, the contexts taking turns, as a title streams them.
    for (rex::u32 i = 0; i < kPairs; ++i) {
      Clear(f, pairs[i]);
      std::memcpy(f.Packet(1, i), f.Packet(0, i + kPairs), kPacketBytes);
    }
    for (const Voice& pair : pairs) {
      Play(f, pair, kPairs);
    }
    CHECK(f.decoder->CountDecoders() >= kPairs);
    for (rex::u32 i = 0; i < kPairs; ++i) {
      INFO("pair " << i);
      CHECK(GoOn(f, pairs[i]) == out[i]);
    }

    // The same context goes on with a mono stream, first without a Clear and then after one.
    Voice mono = pairs[0];
    mono.stereo = false;
    PutNoisePacket(f.Packet(0, 0), kMonoSeed, 2, 0, false);
    out.push_back(Play(f, mono, 1));
    CHECK(std::ranges::any_of(out.back(), [](rex::u8 b) { return b != 0; }));
    Clear(f, mono);
    out.push_back(Play(f, mono, 1));
    CHECK(out[out.size() - 1] == out[out.size() - 2]);
  }
  CHECK(sound[0] == sound[1]);
}
