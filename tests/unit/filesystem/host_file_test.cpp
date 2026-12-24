/**
 * @file        tests/unit/filesystem/host_file_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "rex_test.h"

#if defined(_WIN32)
#include <share.h>
#else
#include <csignal>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>

#include "filesystem/full_transfer.h"
#endif

#include "filesystem/fixture.h"
#include "filesystem/host_file.h"

namespace {

using rex::u8;
using rex::filesystem::Access;
using rex::filesystem::HostFile;
using rex::filesystem::HostFileStat;
using rex::filesystem::HostList;
using rex::filesystem::HostStat;
using rex::filesystem::test::TempFolder;
using rex::filesystem::test::WriteHost;

constexpr std::string_view kPayload = "rexglue";

std::filesystem::path WritePayload(const TempFolder& temp) {
  const auto path = temp.path / "payload.bin";
  WriteHost(path, kPayload);
  return path;
}

}  // namespace

REX_TEST_CASE("OpenExisting read only handle reads", "[filesystem][host]") {
  TempFolder temp;
  auto handle = HostFile::OpenExisting(WritePayload(temp), Access::kReadAccess);
  REQUIRE(handle);

  std::array<u8, 16> buffer{};
  auto read = (*handle)->Read(0, buffer);
  REQUIRE(read);
  CHECK(*read == kPayload.size());
  CHECK(std::string_view(reinterpret_cast<const char*>(buffer.data()), *read) == kPayload);
}

REX_TEST_CASE("OpenExisting read and write handle keeps read access", "[filesystem][host]") {
  TempFolder temp;
  auto handle =
      HostFile::OpenExisting(WritePayload(temp), Access::kReadAccess | Access::kWriteAccess |
                                                     Access::kReadData | Access::kWriteData);
  REQUIRE(handle);

  std::array<u8, 16> buffer{};
  auto read = (*handle)->Read(0, buffer);
  REQUIRE(read);
  CHECK(*read == kPayload.size());

  const std::array<u8, 1> patch{'X'};
  auto written = (*handle)->Write(0, patch);
  REQUIRE(written);
  CHECK(*written == 1);

  read = (*handle)->Read(0, std::span(buffer).first(1));
  REQUIRE(read);
  CHECK(buffer[0] == patch[0]);
}

REX_TEST_CASE("OpenExisting kAllAccess grants both directions", "[filesystem][host]") {
  TempFolder temp;
  auto handle = HostFile::OpenExisting(WritePayload(temp), Access::kAllAccess);
  REQUIRE(handle);

  const std::array<u8, 1> patch{'Z'};
  auto written = (*handle)->Write(0, patch);
  REQUIRE(written);
  CHECK(*written == 1);

  std::array<u8, 1> buffer{};
  auto read = (*handle)->Read(0, buffer);
  REQUIRE(read);
  CHECK(buffer[0] == patch[0]);
}

REX_TEST_CASE("OpenExisting write only handle writes at the requested offset",
              "[filesystem][host]") {
  TempFolder temp;
  const auto path = WritePayload(temp);
  auto handle = HostFile::OpenExisting(path, Access::kWriteAccess | Access::kAppendData);
  REQUIRE(handle);

  const std::array<u8, 1> patch{'Q'};
  auto written = (*handle)->Write(1, patch);
  REQUIRE(written);
  CHECK(*written == 1);
  REQUIRE((*handle)->Flush());
  handle->reset();

  auto reader = HostFile::OpenExisting(path, Access::kReadAccess);
  REQUIRE(reader);
  std::array<u8, 16> buffer{};
  auto read = (*reader)->Read(0, buffer);
  REQUIRE(read);
  CHECK(*read == kPayload.size());
  CHECK(buffer[1] == patch[0]);
}

REX_TEST_CASE("OpenExisting write only handle refuses reads", "[filesystem][host]") {
  TempFolder temp;
  auto handle = HostFile::OpenExisting(WritePayload(temp), Access::kWriteAccess);
  REQUIRE(handle);

  std::array<u8, 16> buffer{};
  CHECK_FALSE((*handle)->Read(0, buffer));
}

REX_TEST_CASE("A read at or past the end returns 0 bytes", "[filesystem][host]") {
  TempFolder temp;
  auto handle = HostFile::OpenExisting(WritePayload(temp), Access::kReadAccess);
  REQUIRE(handle);

  std::array<u8, 16> buffer{};
  auto at_end = (*handle)->Read(kPayload.size(), buffer);
  REQUIRE(at_end);
  CHECK(*at_end == 0);
  auto past_end = (*handle)->Read(kPayload.size() + 100, buffer);
  REQUIRE(past_end);
  CHECK(*past_end == 0);
}

REX_TEST_CASE("SetLength is exact while another thread reads", "[filesystem][host]") {
  TempFolder temp;
  auto handle =
      HostFile::OpenExisting(WritePayload(temp), Access::kReadAccess | Access::kWriteAccess |
                                                     Access::kReadData | Access::kWriteData);
  REQUIRE(handle);
  HostFile& file = **handle;

  std::atomic<bool> stop = false;
  std::atomic<bool> read_failed = false;
  std::jthread reader([&] {
    std::array<u8, 1> byte{};
    while (!stop.load(std::memory_order_relaxed)) {
      if (!file.Read(0, byte)) {
        read_failed = true;
      }
    }
  });
  bool exact = true;
  for (u64 i = 0; i < 2000 && exact; ++i) {
    const u64 length = (i % 2 == 0) ? 4096 : 8192;
    REQUIRE(file.SetLength(length));
    std::array<u8, 1> byte{};
    auto last = file.Read(length - 1, byte);
    auto after = file.Read(length, byte);
    exact = last && *last == 1 && after && *after == 0;
  }
  stop = true;
  CHECK(exact);
  CHECK_FALSE(read_failed);
}

REX_TEST_CASE("HostList reports a link to a folder as a folder", "[filesystem][host]") {
  TempFolder temp;
  std::filesystem::create_directories(temp.path / "real");
  std::error_code ec;
  std::filesystem::create_directory_symlink(temp.path / "real", temp.path / "link", ec);
  if (ec) {
    SKIP("the host refuses folder links, " << ec.message());
  }

  const std::vector<HostFileStat> children = HostList(temp.path);
  REQUIRE(children.size() == 2);
  for (const HostFileStat& child : children) {
    CHECK(child.directory);
    CHECK(child.size == 0);
  }
}

REX_TEST_CASE("HostStat names the entry as the folder holds it", "[filesystem][host][case]") {
  TempFolder temp;
  std::filesystem::create_directories(temp.path / "Save1");
  const std::optional<HostFileStat> info = HostStat(temp.path / "SAVE1");
  if (!info) {
    SKIP("the host distinguishes names by case");
  }
  CHECK(info->name == "Save1");
  std::filesystem::create_directories(temp.path / "Save2");
  CHECK_FALSE(HostStat(temp.path / "Sav*"));
  CHECK_FALSE(HostStat(temp.path / "Save?"));
}

#if defined(_WIN32)
REX_TEST_CASE("OpenExisting of a file another handle locks is kSharingViolation",
              "[filesystem][host]") {
  TempFolder temp;
  const auto path = WritePayload(temp);
  FILE* locked = _wfsopen(path.c_str(), L"r+b", _SH_DENYRW);
  REQUIRE(locked);
  auto handle = HostFile::OpenExisting(path, Access::kReadAccess);
  std::fclose(locked);
  REQUIRE_FALSE(handle);
  CHECK(rex::filesystem::CodeOf(handle.error()) ==
        rex::filesystem::FileSystemError::kSharingViolation);
}
#endif

REX_TEST_CASE("OpenExisting of a missing file is kNotFound", "[filesystem][host]") {
  TempFolder temp;
  auto handle = HostFile::OpenExisting(temp.path / "missing.bin", Access::kReadAccess);
  REQUIRE_FALSE(handle);
  CHECK(rex::filesystem::CodeOf(handle.error()) == rex::filesystem::FileSystemError::kNotFound);
}

#if !defined(_WIN32)

REX_TEST_CASE("a transfer the host cuts short goes on until every byte is moved",
              "[filesystem][host]") {
  std::vector<std::pair<size_t, size_t>> calls;
  const auto moved = rex::filesystem::TransferAll(10, [&](size_t done, size_t left) -> ssize_t {
    calls.emplace_back(done, left);
    if (calls.size() == 2) {
      errno = EINTR;
      return -1;
    }
    return static_cast<ssize_t>(std::min<size_t>(left, 4));
  });
  CHECK(moved == size_t{10});
  CHECK(calls == std::vector<std::pair<size_t, size_t>>{{0, 10}, {4, 6}, {4, 6}, {8, 2}});

  CHECK(rex::filesystem::TransferAll(10, [](size_t done, size_t) -> ssize_t {
          return done == 0 ? 3 : 0;
        }) == size_t{3});
  CHECK_FALSE(rex::filesystem::TransferAll(10, [](size_t done, size_t) -> ssize_t {
    errno = ENOSPC;
    return done == 0 ? 3 : -1;
  }));
}

REX_TEST_CASE("a host write that stops moving bytes is a full disk", "[filesystem][host]") {
  errno = 0;
  CHECK_FALSE(rex::filesystem::WriteAll(
      10, [](size_t done, size_t) -> ssize_t { return done == 0 ? 3 : 0; }));
  CHECK(errno == ENOSPC);
  CHECK(rex::filesystem::WriteAll(
      10, [](size_t, size_t left) -> ssize_t { return static_cast<ssize_t>(left); }));
  CHECK(rex::filesystem::WriteAll(0, [](size_t, size_t) -> ssize_t { return 0; }));
}

REX_TEST_CASE("a write the host cannot finish is an error", "[filesystem][host]") {
  TempFolder temp;
  auto handle = HostFile::OpenExisting(WritePayload(temp), Access::kWriteAccess);
  REQUIRE(handle);
  // At the file size limit the host writes up to it and reports success, as at a full disk.
  constexpr rlim_t kLimit = 64 << 20;
  const std::array<u8, 16> bytes{};
  rlimit old{};
  REQUIRE(getrlimit(RLIMIT_FSIZE, &old) == 0);
  const auto old_handler = std::signal(SIGXFSZ, SIG_IGN);
  const rlimit limit{kLimit, old.rlim_max};
  REQUIRE(setrlimit(RLIMIT_FSIZE, &limit) == 0);
  const auto written = (*handle)->Write(kLimit - 8, bytes);
  CHECK(setrlimit(RLIMIT_FSIZE, &old) == 0);
  std::signal(SIGXFSZ, old_handler);
  CHECK_FALSE(written);
}

REX_TEST_CASE("a later change of a file leaves its creation time", "[filesystem][host]") {
  TempFolder temp;
  const auto path = WritePayload(temp);
#if defined(__linux__)
  struct statx extended{};
  if (statx(AT_FDCWD, path.c_str(), 0, STATX_BTIME, &extended) != 0 ||
      (extended.stx_mask & STATX_BTIME) == 0) {
    SKIP("this file system keeps no creation time");
  }
#endif
  const auto before = HostStat(path);
  REQUIRE(before);
  // The times hold whole seconds.
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  std::filesystem::permissions(path, std::filesystem::perms::owner_all);
  const auto after = HostStat(path);
  REQUIRE(after);
  CHECK(after->create_time == before->create_time);
  const auto listed = HostList(temp.path);
  REQUIRE(listed.size() == 1);
  CHECK(listed[0].create_time == before->create_time);
}

#endif
