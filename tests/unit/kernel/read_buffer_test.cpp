/**
 * @file        tests/unit/kernel/read_buffer_test.cpp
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
#include <string>

#include <rex/filesystem/file_system.h>
#include <rex/filesystem/mount.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>
#include <rex/types.h>

#include "kernel_fixture.h"
#include "kernel/title_state.h"

using rex::u32;
using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

constexpr u32 kMemCommit = 0x1000;
constexpr u32 kMemReserve = 0x2000;
constexpr u32 kReadOnly = 0x02;
constexpr u32 kReadWrite = 0x04;
constexpr u32 kPage = 0x10000;
constexpr u32 kLength = 0x20;
constexpr u32 kViolation = rex::kernel::X_STATUS_ACCESS_VIOLATION;

/** Reserves two pages and commits the first one. */
u32 AllocPages(Caller& c) {
  const u32 base_ptr = c.Alloc(4);
  const u32 size_ptr = c.Alloc(4);
  c.Store32(size_ptr, 2 * kPage);
  REQUIRE(c.Kernel("NtAllocateVirtualMemory", {base_ptr, size_ptr, kMemReserve, kReadWrite, 0}) ==
          0);
  c.Store32(size_ptr, kPage);
  REQUIRE(c.Kernel("NtAllocateVirtualMemory", {base_ptr, size_ptr, kMemCommit, kReadWrite, 0}) ==
          0);
  return c.Load32(base_ptr);
}

void Protect(Caller& c, u32 address, u32 protect) {
  const u32 base_ptr = c.Alloc(4);
  const u32 size_ptr = c.Alloc(4);
  c.Store32(base_ptr, address);
  c.Store32(size_ptr, kPage);
  REQUIRE(c.Kernel("NtProtectVirtualMemory", {base_ptr, size_ptr, protect, c.Alloc(4), 0}) == 0);
}

/** Runs the reads on a file of kLength bytes. */
void CheckReads(Caller& c, const std::string& path) {
  const u32 handle_ptr = c.Alloc(4);
  REQUIRE(c.Kernel("NtCreateFile", {handle_ptr, 0x80100000, c.AllocAttributes(path), c.Alloc(8), 0,
                                    0, 3, 1, 0x20}) == 0);
  const u32 handle = c.Load32(handle_ptr);
  const u32 start = c.AllocQuad(0);
  const auto read = [&](u32 buffer, u32 length) {
    return c.Kernel("NtReadFile", {handle, 0, 0, 0, c.Alloc(8), buffer, length, start});
  };
  const u32 pages = AllocPages(c);
  CHECK(read(pages, kLength) == 0);
  CHECK(read(pages + kPage, kLength) == kViolation);
  CHECK(read(pages + kPage - 8, kLength) == kViolation);
  // The file ends before the buffer reaches the page that is not there.
  CHECK(read(pages + kPage - kLength, 2 * kLength) == 0);
  Protect(c, pages, kReadOnly);
  CHECK(read(pages, kLength) == kViolation);
  Protect(c, pages, kReadWrite);
  CHECK(read(pages, kLength) == 0);
  CHECK(c.Kernel("NtClose", {handle}) == 0);
}

}  // namespace

REX_TEST_CASE("read buffer: a host file read into a page it cannot write is refused",
              "[kernel][files]") {
  KernelFixture fixture([](const std::filesystem::path& root) {
    std::filesystem::create_directories(root / "scratch");
    std::ofstream(root / "scratch" / "r.bin", std::ios::binary) << std::string(kLength, 'r');
  });
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  rex::filesystem::MountEntry entry;
  entry.path = "\\Device\\Scratch";
  entry.source = fixture.GetRoot() / "scratch";
  REQUIRE(file_system->Mount(entry));
  fixture.RunOnGuestThread([](Caller& c) { CheckReads(c, "\\Device\\Scratch\\r.bin"); });
}

REX_TEST_CASE("read buffer: a memory file read into a page it cannot write is refused",
              "[kernel][files]") {
  KernelFixture fixture;
  auto* file_system = StateOf(fixture.GetRuntime()).GetFileSystem();
  rex::filesystem::MountEntry entry;
  entry.path = "\\Device\\Mem";
  entry.type = rex::filesystem::ProviderType::kMemory;
  entry.flags = rex::filesystem::MountFlags::kWritable;
  REQUIRE(file_system->Mount(entry));
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 handle_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateFile",
                     {handle_ptr, 0x40100000, c.AllocAttributes("\\Device\\Mem\\r.bin"), c.Alloc(8),
                      0, 0, 3, 2, 0x20}) == 0);
    const u32 handle = c.Load32(handle_ptr);
    REQUIRE(c.Kernel("NtWriteFile", {handle, 0, 0, 0, c.Alloc(8), rex::test::PutFilled(c, kLength),
                                     kLength, 0}) == 0);
    REQUIRE(c.Kernel("NtClose", {handle}) == 0);
    CheckReads(c, "\\Device\\Mem\\r.bin");
  });
}
