/**
 * @file        tests/unit/kernel/file_position_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include <rex/filesystem/directory.h>
#include <rex/filesystem/file.h>
#include <rex/filesystem/file_system.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/mount.h>
#include <rex/kernel/object/file_object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>
#include <rex/result.h>
#include <rex/types.h>

#include "kernel_fixture.h"
#include "kernel/title_state.h"

using rex::i64;
using rex::u32;
using rex::u64;
using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

constexpr u32 kSynchronous = 0x20;
constexpr i64 kUseFilePosition = -2;
constexpr i64 kEndOfFile = -1;

/** Makes scratch:\p.bin with byte i holding the value i, and mounts the folder it is in. */
struct ScratchFile {
  explicit ScratchFile(int size)
      : fixture([size](const std::filesystem::path& root) {
          std::filesystem::create_directories(root / "scratch");
          std::ofstream out(root / "scratch" / "p.bin", std::ios::binary);
          for (int i = 0; i < size; ++i) {
            out.put(static_cast<char>(i));
          }
        }) {
    namespace fs = rex::filesystem;
    auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
    REQUIRE(file_system);
    REQUIRE(file_system->Mount({"\\Device\\Scratch",
                                fs::ProviderType::kHostDirectory,
                                fixture.GetRoot() / "scratch",
                                fs::MountFlags::kWritable,
                                {},
                                {},
                                {},
                                {}}));
    REQUIRE(file_system->Link("scratch:", "\\Device\\Scratch"));
  }

  std::string Contents() const {
    std::ifstream in(fixture.GetRoot() / "scratch" / "p.bin", std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
  }

  KernelFixture fixture;
};

u32 Open(Caller& c, u32 create_options, u32 access = 0xC0100000) {
  const u32 handle_ptr = c.Alloc(4);
  REQUIRE(c.Kernel("NtCreateFile", {handle_ptr, access, c.AllocAttributes("scratch:\\p.bin"),
                                    c.Alloc(8), 0, 0, 3, 1, create_options}) == 0);
  return c.Load32(handle_ptr);
}

u64 Position(Caller& c, u32 handle) {
  return c.GetRuntime().GetObjectTable().Get<rex::kernel::FileObject>(handle)->GetPosition();
}

/** Reads bytes, at the current position when offset_ptr is 0, and returns the first one. */
u32 ReadFirst(Caller& c, u32 handle, u32 length, u32 offset_ptr) {
  const u32 buffer = c.Alloc(length);
  CHECK(c.Kernel("NtReadFile", {handle, 0, 0, 0, c.Alloc(8), buffer, length, offset_ptr}) == 0);
  return c.Load8(buffer);
}

u32 WriteText(Caller& c, u32 handle, const char* text, u32 offset_ptr) {
  const u32 length = static_cast<u32>(std::char_traits<char>::length(text));
  return c.Kernel("NtWriteFile",
                  {handle, 0, 0, 0, c.Alloc(8), c.AllocString(text), length, offset_ptr});
}

/** A file opened to append only, whose host moves three bytes of any write. */
class ShortFile final : public rex::filesystem::IFile {
 public:
  rex::filesystem::FileStat GetInfo() const override { return {}; }
  void Refresh() override {}
  rex::filesystem::Access GetAccess() const override {
    return rex::filesystem::Access::kAppendData;
  }
  rex::filesystem::VolumeStat GetVolume() const override { return {}; }
  rex::Result<size_t> Read(std::span<rex::u8>, u64) override { return size_t{0}; }
  rex::Result<size_t> Write(std::span<const rex::u8>, u64) override { return size_t{3}; }
  rex::Result<rex::filesystem::Appended> Append(std::span<const rex::u8>) override {
    return rex::filesystem::Appended{100, 3};
  }
  rex::Result<void> SetLength(u64) override { return rex::Ok(); }
  rex::Result<void> Flush() override { return rex::Ok(); }
  rex::Result<void> SetAttributes(rex::filesystem::FileAttributes) override { return rex::Ok(); }
  rex::Result<void> SetTimes(const rex::filesystem::FileTimes&) override { return rex::Ok(); }
  void SetDeleteOnClose(bool) override {}
  rex::Result<std::unique_ptr<rex::filesystem::IDirectory>> List(std::string_view) override {
    return Unsupported<std::unique_ptr<rex::filesystem::IDirectory>>();
  }
  rex::Result<std::span<const rex::u8>> View() override {
    return Unsupported<std::span<const rex::u8>>();
  }

 private:
  template <typename T>
  static rex::Result<T> Unsupported() {
    return rex::Err<T>(
        rex::filesystem::BuildError(rex::filesystem::FileSystemError::kUnsupported, "no such call"));
  }
};

}  // namespace

REX_TEST_CASE("file position: an append the host cuts short reports the bytes it wrote",
              "[kernel][files]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    rex::kernel::FileObject file(std::make_unique<ShortFile>(), true, false);
    u32 written = 0;
    CHECK(file.Write(c.GetRuntime(), c.AllocString("abcdefgh"), 8, 0, &written, 0) == 0);
    CHECK(written == 3);
    CHECK(file.GetPosition() == 103);
  });
}

REX_TEST_CASE("file position: a read with an offset leaves it after the bytes read",
              "[kernel][files]") {
  ScratchFile file(32);
  file.fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = Open(c, kSynchronous);
    CHECK(ReadFirst(c, handle, 4, 0) == 0);
    CHECK(ReadFirst(c, handle, 4, 0) == 4);
    CHECK(ReadFirst(c, handle, 2, c.AllocQuad(0)) == 0);
    CHECK(Position(c, handle) == 2);
    CHECK(ReadFirst(c, handle, 2, 0) == 2);
    CHECK(ReadFirst(c, handle, 3, c.AllocQuad(20)) == 20);
    CHECK(ReadFirst(c, handle, 1, 0) == 23);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("file position: a write with an offset leaves it after the bytes written",
              "[kernel][files]") {
  ScratchFile file(4);
  file.fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = Open(c, kSynchronous);
    CHECK(WriteText(c, handle, "abcdefghij", c.AllocQuad(0)) == 0);
    CHECK(WriteText(c, handle, "XY", c.AllocQuad(4)) == 0);
    CHECK(Position(c, handle) == 6);
    CHECK(WriteText(c, handle, "Z", 0) == 0);
    CHECK(WriteText(c, handle, "Q", c.AllocQuad(0)) == 0);
    CHECK(WriteText(c, handle, "R", 0) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
  CHECK(file.Contents() == "QRcdXYZhij");
}

REX_TEST_CASE("file position: the special offsets name the position and the end of the file",
              "[kernel][files]") {
  ScratchFile file(8);
  file.fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = Open(c, kSynchronous);
    CHECK(ReadFirst(c, handle, 2, 0) == 0);
    CHECK(ReadFirst(c, handle, 1, c.AllocQuad(kUseFilePosition)) == 2);
    CHECK(WriteText(c, handle, "D", c.AllocQuad(kUseFilePosition)) == 0);
    CHECK(Position(c, handle) == 4);
    CHECK(WriteText(c, handle, "end", c.AllocQuad(kEndOfFile)) == 0);
    CHECK(Position(c, handle) == 11);
    CHECK(WriteText(c, handle, "!", 0) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
  CHECK(file.Contents() == std::string("\0\1\2D\4\5\6\7end!", 12));
}

REX_TEST_CASE("file position: other negative offsets are an invalid parameter", "[kernel][files]") {
  ScratchFile file(8);
  file.fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kInvalid = rex::kernel::X_STATUS_INVALID_PARAMETER;
    const u32 handle = Open(c, kSynchronous);
    const u32 buffer = c.Alloc(4);
    const u32 segments = c.Alloc(8);
    c.Store32(segments, buffer);
    for (const i64 offset : {i64{-1}, i64{-3}, i64{-0x100000000}}) {
      const u32 offset_ptr = c.AllocQuad(offset);
      CHECK(c.Kernel("NtReadFile", {handle, 0, 0, 0, c.Alloc(8), buffer, 4, offset_ptr}) ==
            kInvalid);
      CHECK(c.Kernel("NtReadFileScatter",
                     {handle, 0, 0, 0, c.Alloc(8), segments, 4, offset_ptr}) == kInvalid);
    }
    CHECK(WriteText(c, handle, "x", c.AllocQuad(-3)) == kInvalid);
    CHECK(Position(c, handle) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("file position: an offset on an asynchronous handle leaves it alone",
              "[kernel][files]") {
  ScratchFile file(32);
  file.fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = Open(c, 0);
    CHECK(ReadFirst(c, handle, 4, c.AllocQuad(8)) == 8);
    CHECK(Position(c, handle) == 0);
    CHECK(WriteText(c, handle, "ab", c.AllocQuad(4)) == 0);
    CHECK(Position(c, handle) == 0);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("file position: a scatter read starts at its offset and moves the position",
              "[kernel][files]") {
  ScratchFile file(32);
  file.fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = Open(c, kSynchronous);
    const u32 buffer = c.Alloc(8);
    const u32 segments = c.Alloc(8);
    c.Store32(segments, buffer);
    const auto scatter = [&](u32 offset_ptr) {
      CHECK(c.Kernel("NtReadFileScatter",
                     {handle, 0, 0, 0, c.Alloc(8), segments, 4, offset_ptr}) == 0);
      return c.Load8(buffer);
    };
    CHECK(ReadFirst(c, handle, 8, 0) == 0);
    CHECK(scatter(c.AllocQuad(0)) == 0);
    CHECK(Position(c, handle) == 4);
    CHECK(scatter(0) == 4);
    CHECK(scatter(c.AllocQuad(16)) == 16);
    CHECK(scatter(c.AllocQuad(kUseFilePosition)) == 20);
    CHECK(Position(c, handle) == 24);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("file position: a handle that may only append writes at the end", "[kernel][files]") {
  ScratchFile file(4);
  file.fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = Open(c, kSynchronous, 0x00100004);
    CHECK(WriteText(c, handle, "ab", 0) == 0);
    CHECK(WriteText(c, handle, "cd", c.AllocQuad(1)) == 0);
    CHECK(Position(c, handle) == 8);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
  CHECK(file.Contents() == std::string("\0\1\2\3abcd", 8));
}

REX_TEST_CASE("file position: a scatter read of several pages reads them in order",
              "[kernel][files]") {
  ScratchFile file(0x4000);
  file.fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle = Open(c, kSynchronous);
    const u32 buffer = c.Alloc(0x2800);
    const u32 segments = c.Alloc(16);
    // Pages in reverse, so an offset taken twice or skipped shows.
    c.Store32(segments, buffer + 0x1800);
    c.Store32(segments + 4, buffer);
    CHECK(c.Kernel("NtReadFileScatter", {handle, 0, 0, 0, c.Alloc(8), segments, 0x1800,
                                         c.AllocQuad(0x11)}) == 0);
    CHECK(c.Load8(buffer + 0x1800) == 0x11);
    CHECK(c.Load8(buffer + 0x7FF) == 0x10);
    CHECK(Position(c, handle) == 0x1811);
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("file position: a scatter read across the end of the file returns what is there",
              "[kernel][files]") {
  // One file ends inside the second page of the read, the other exactly between the two.
  for (const int size : {0x1100, 0x1000}) {
    INFO(size);
    ScratchFile file(size);
    file.fixture.RunOnGuestThread([size](Caller& c) {
      const u32 handle = Open(c, kSynchronous);
      const u32 buffer = c.Alloc(0x3000);
      const u32 segments = c.Alloc(16);
      for (u32 i = 0; i < 3; ++i) {
        c.Store32(segments + 4 * i, buffer + 0x1000 * i);
      }
      const u32 status_block = c.Alloc(8);
      const auto scatter = [&](i64 offset) {
        return c.Kernel("NtReadFileScatter", {handle, 0, 0, 0, status_block, segments, 0x3000,
                                              c.AllocQuad(offset)});
      };
      CHECK(scatter(0) == 0);
      CHECK(c.Load32(status_block + 4) == static_cast<u32>(size));
      CHECK(Position(c, handle) == static_cast<u32>(size));
      CHECK(scatter(size) == rex::kernel::X_STATUS_END_OF_FILE);
      CHECK(c.Kernel("NtClose", {handle}) == 0);
    });
  }
}
