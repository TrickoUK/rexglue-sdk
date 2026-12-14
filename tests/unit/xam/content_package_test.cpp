/**
 * @file        tests/unit/xam/content_package_test.cpp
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
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "rex_test.h"

#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_system_factory.h>
#include <rex/filesystem/stfs.h>
#include <rex/kernel/types/status.h>
#include <rex/module.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/logger.h>
#include <rex/platform/lock_order.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/utility.h>
#include <rex/xam/content_manager.h>
#include <rex/xam/user_profile.h>

#include "fixture_dir.h"
#include "kernel/kernel_fixture.h"
#include "xam/xam_state.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

constexpr rex::u32 kPackageTitleId = 0x52455831;

constexpr std::streamoff kContentIdOffset = 0x32C;

std::filesystem::path CopyPackage(const KernelFixture& fixture, const std::string& name) {
  const std::filesystem::path copy = fixture.GetRoot() / name;
  std::filesystem::copy_file(rex::test::GetFixtureFolder() / "stfs_con.bin", copy,
                             std::filesystem::copy_options::overwrite_existing);
  return copy;
}

size_t CountEntries(const std::filesystem::path& root) {
  size_t count = 0;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
    (void)entry;
    ++count;
  }
  return count;
}

bool HasFileNamed(const std::filesystem::path& root, std::string_view name) {
  for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
    if (entry.path().filename() == name) {
      return true;
    }
  }
  return false;
}

constexpr rex::xam::InstallOptions kAnyTitle{.require_running_title = false};
constexpr rex::xam::InstallOptions kAnyTitleInPlace{.require_running_title = false,
                                                    .extract = false};

std::atomic<int> g_violations{0};

void CountViolation(rex::platform::LockRank, rex::platform::LockRank) {
  ++g_violations;
}

void ShortenFileTable(const std::filesystem::path& package) {
  std::fstream stream(package, std::ios::in | std::ios::out | std::ios::binary);
  REQUIRE(stream.is_open());
  rex::filesystem::XContentPackageHeader header;
  stream.read(reinterpret_cast<char*>(&header), sizeof(header));
  REQUIRE(stream);
  ++header.metadata.volume_descriptor.stfs.file_table_block_count;
  stream.seekp(0);
  stream.write(reinterpret_cast<const char*>(&header), sizeof(header));
  REQUIRE(stream);
}

class HoldingSink final : public rex::log::ILogSink {
 public:
  void Write(const rex::log::Message& message) override {
    if (!message.text.contains("directory blocks")) {
      return;
    }
    std::unique_lock lock(mutex_);
    held_ = true;
    changed_.notify_all();
    changed_.wait_for(lock, std::chrono::seconds(10), [this] { return released_; });
  }

  void Flush() override {}

  bool WaitHeld() {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, std::chrono::seconds(10), [this] { return held_; });
  }

  void Release() {
    {
      std::lock_guard lock(mutex_);
      released_ = true;
    }
    changed_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool held_ = false;
  bool released_ = false;
};

// A made-up content ID: seed, seed + 1, ...
std::array<rex::u8, 20> MakeContentId(rex::u8 seed) {
  std::array<rex::u8, 20> id{};
  for (size_t i = 0; i < id.size(); ++i) {
    id[i] = static_cast<rex::u8>(seed + i);
  }
  return id;
}

// The content tree name of a package, its content ID in hex.
std::string ContentIdName(rex::u8 seed) {
  std::string name;
  for (const rex::u8 byte : MakeContentId(seed)) {
    name += std::format("{:02X}", byte);
  }
  return name;
}

// Copies the fixture package to path with another title, type and content ID.
void WritePackage(const std::filesystem::path& path, rex::u32 title_id,
                  rex::kernel::XContentType content_type, rex::u8 seed,
                  rex::filesystem::XContentVolumeType volume =
                      rex::filesystem::XContentVolumeType::kSTFS,
                  rex::u32 license_mask = 0) {
  std::filesystem::create_directories(path.parent_path());
  std::filesystem::copy_file(rex::test::GetFixtureFolder() / "stfs_con.bin", path,
                             std::filesystem::copy_options::overwrite_existing);
  std::fstream stream(path, std::ios::in | std::ios::out | std::ios::binary);
  REQUIRE(stream.is_open());
  rex::filesystem::XContentPackageHeader header;
  stream.read(reinterpret_cast<char*>(&header), sizeof(header));
  REQUIRE(stream);
  header.metadata.execution_info.title_id = title_id;
  header.metadata.content_type = content_type;
  header.metadata.volume_type = volume;
  const std::array<rex::u8, 20> id = MakeContentId(seed);
  std::copy(id.begin(), id.end(), std::begin(header.header.content_id));
  if (license_mask != 0) {
    for (auto& license : header.header.licenses) {
      license.licensee_id = 0;
      license.license_bits = 0;
      license.license_flags = 0;
    }
    header.header.licenses[0].licensee_id = 0;
    header.header.licenses[0].license_bits = license_mask;
    header.header.licenses[0].license_flags = 1;
  }
  stream.seekp(0);
  stream.write(reinterpret_cast<const char*>(&header), sizeof(header));
  REQUIRE(stream);
}

// One made-up license table entry: licensee, bits, flags.
struct LicenseEntry {
  rex::u64 licensee = 0;
  rex::u32 bits = 0;
  rex::u32 flags = 0;
};

// Replaces the license table of a package file with these entries (the rest unused).
void WriteLicenses(const std::filesystem::path& path, std::initializer_list<LicenseEntry> entries) {
  std::fstream stream(path, std::ios::in | std::ios::out | std::ios::binary);
  REQUIRE(stream.is_open());
  rex::filesystem::XContentPackageHeader header;
  stream.read(reinterpret_cast<char*>(&header), sizeof(header));
  REQUIRE(stream);
  for (auto& license : header.header.licenses) {
    license.licensee_id = 0;
    license.license_bits = 0;
    license.license_flags = 0;
  }
  size_t i = 0;
  for (const LicenseEntry& entry : entries) {
    header.header.licenses[i].licensee_id = entry.licensee;
    header.header.licenses[i].license_bits = entry.bits;
    header.header.licenses[i].license_flags = entry.flags;
    ++i;
  }
  stream.seekp(0);
  stream.write(reinterpret_cast<const char*>(&header), sizeof(header));
  REQUIRE(stream);
}

// The folder of a content tree entry, found by name under the fixture root.
std::filesystem::path FindTreeFolder(const KernelFixture& fixture, const std::string& name) {
  for (const auto& entry : std::filesystem::recursive_directory_iterator(fixture.GetRoot())) {
    if (entry.is_directory() && entry.path().filename() == name) {
      return entry.path();
    }
  }
  return {};
}

bool IsListed(rex::xam::IContentManager& manager,
              const rex::kernel::XCONTENT_AGGREGATE_DATA& data) {
  for (const auto& listed : manager.ListContent(1, 0, data.content_type, data.title_id)) {
    if (listed.GetFileName() == data.GetFileName()) {
      return true;
    }
  }
  return false;
}

}  // namespace

REX_TEST_CASE("InspectPackage reads the header and writes nothing", "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path package = CopyPackage(fixture, "package.bin");
    std::array<rex::u8, 20> content_id{};
    for (size_t i = 0; i < content_id.size(); ++i) {
      content_id[i] = static_cast<rex::u8>(0xA0 + i);
    }
    {
      std::fstream stream(package, std::ios::in | std::ios::out | std::ios::binary);
      REQUIRE(stream.is_open());
      stream.seekp(kContentIdOffset);
      stream.write(reinterpret_cast<const char*>(content_id.data()),
                   static_cast<std::streamsize>(content_id.size()));
    }
    const size_t before = CountEntries(fixture.GetRoot());
    auto info = manager.InspectPackage(package);
    REQUIRE(info);
    CHECK(info->title_id == kPackageTitleId);
    CHECK(info->content_id == content_id);
    auto* files = REX_INTERFACE(rex::filesystem::IFileSystemFactory);
    REQUIRE(files);
    auto header = files->ReadPackageHeader(package);
    REQUIRE(header);
    CHECK(std::equal(info->content_id.begin(), info->content_id.end(),
                     std::begin(header->header.content_id)));
    CHECK(CountEntries(fixture.GetRoot()) == before);
    CHECK(manager.ListInstalledPackages(kPackageTitleId).empty());

    auto disc = manager.InspectPackage(rex::test::GetFixtureFolder() / "gdfx.iso");
    REQUIRE_FALSE(disc);
    CHECK(rex::filesystem::CodeOf(disc.error()) == rex::filesystem::FileSystemError::kCorrupt);
    CHECK_FALSE(manager.InspectPackage(rex::test::GetFixtureFolder() / "missing.bin"));
  });
}

REX_TEST_CASE("InstallContent refuses a package of another title unless told otherwise",
              "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path package = CopyPackage(fixture, "package.bin");
    auto refused = manager.InstallContent(package);
    REQUIRE_FALSE(refused);
    CHECK(refused.error().category == rex::ErrorCategory::kValidation);
    CHECK(manager.ListInstalledPackages(kPackageTitleId).empty());

    REQUIRE(manager.InstallContent(package, kAnyTitle));
    CHECK(manager.ListInstalledPackages(kPackageTitleId).size() == 1);
  });
}

REX_TEST_CASE("A disabled package looks like one that is not installed", "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    auto installed = manager.InstallContent(CopyPackage(fixture, "package.bin"), kAnyTitle);
    REQUIRE(installed);
    const rex::kernel::XCONTENT_AGGREGATE_DATA data = *installed;
    const auto info_content_id =
        manager.InspectPackage(rex::test::GetFixtureFolder() / "stfs_con.bin")->content_id;
    CHECK(IsListed(manager, data));
    CHECK(manager.HasContent(0, data));

    REQUIRE(manager.SetContentEnabled(data, false));
    CHECK_FALSE(IsListed(manager, data));
    CHECK_FALSE(manager.HasContent(0, data));
    CHECK_FALSE(manager.OpenContent("dlc", 0, data));
    const auto packages = manager.ListInstalledPackages(kPackageTitleId);
    REQUIRE(packages.size() == 1);
    CHECK(packages[0].info.content_id == info_content_id);
    CHECK_FALSE(packages[0].enabled);
    CHECK_FALSE(packages[0].in_place);

    REQUIRE(manager.SetContentEnabled(data, true));
    CHECK(IsListed(manager, data));
    CHECK(manager.HasContent(0, data));
    REQUIRE(manager.OpenContent("dlc", 0, data));
    REQUIRE(manager.CloseContent("dlc"));
    CHECK(manager.ListInstalledPackages(kPackageTitleId)[0].enabled);
  });
}

REX_TEST_CASE("A profile flag wins over the all profiles flag", "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const u64 profile = rex::xam::CurrentXAM().GetUserProfile().GetXUID();
    auto installed = manager.InstallContent(CopyPackage(fixture, "package.bin"), kAnyTitle);
    INFO("install error " << (installed ? std::string() : installed.error().GetDescription()));
    REQUIRE(installed);
    const rex::kernel::XCONTENT_AGGREGATE_DATA data = *installed;

    REQUIRE(manager.SetContentEnabled(data, false));
    REQUIRE(manager.SetContentEnabled(data, true, profile));
    CHECK(manager.HasContent(0, data));

    REQUIRE(manager.SetContentEnabled(data, true));
    REQUIRE(manager.SetContentEnabled(data, false, profile));
    CHECK_FALSE(manager.HasContent(0, data));

    REQUIRE(manager.SetContentEnabled(data, false, profile + 1));
    REQUIRE(manager.SetContentEnabled(data, true, profile));
    CHECK(manager.HasContent(0, data));
  });
}

REX_TEST_CASE("An in place package opens and reads without extracting", "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    auto installed = manager.InstallContent(CopyPackage(fixture, "inplace.bin"), kAnyTitleInPlace);
    REQUIRE(installed);
    const auto packages = manager.ListInstalledPackages(kPackageTitleId);
    REQUIRE(packages.size() == 1);
    CHECK(packages[0].in_place);
    CHECK_FALSE(HasFileNamed(fixture.GetRoot(), "a.txt"));

    REQUIRE(manager.OpenContent("dlc", 0, *installed));
    auto stat = c.GetRuntime().GetFileSystem().Stat("dlc:\\a.txt");
    REQUIRE(stat);
    CHECK(stat->size > 0);
    auto opened = c.GetRuntime().GetFileSystem().Open("dlc:\\a.txt", {});
    REQUIRE(opened);
    std::vector<rex::u8> bytes(static_cast<size_t>(stat->size));
    auto read = opened->file->Read(bytes, 0);
    REQUIRE(read);
    CHECK(*read == bytes.size());
    opened->file.reset();
    REQUIRE(manager.CloseContent("dlc"));
    CHECK_FALSE(HasFileNamed(fixture.GetRoot(), "a.txt"));
  });
}

REX_TEST_CASE("Deleting an in place package leaves the original file", "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path source = CopyPackage(fixture, "inplace.bin");
    auto installed = manager.InstallContent(source, kAnyTitleInPlace);
    REQUIRE(installed);
    REQUIRE(manager.SetContentEnabled(*installed, false));

    REQUIRE(manager.DeleteContent(0, *installed));
    CHECK(std::filesystem::exists(source));
    CHECK(manager.ListInstalledPackages(kPackageTitleId).empty());
    CHECK_FALSE(manager.HasContent(0, *installed));

    auto again = manager.InstallContent(source, kAnyTitleInPlace);
    REQUIRE(again);
    CHECK(manager.ListInstalledPackages(kPackageTitleId)[0].enabled);
  });
}

REX_TEST_CASE("Content writes under a folder that is a file return an error", "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    auto installed = manager.InstallContent(CopyPackage(fixture, "package.bin"), kAnyTitle);
    REQUIRE(installed);
    std::filesystem::path content_root;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(fixture.GetRoot())) {
      if (entry.path().filename() == "0000000000000000") {
        content_root = entry.path().parent_path();
        break;
      }
    }
    REQUIRE_FALSE(content_root.empty());

    constexpr rex::u64 kBlockedXuid = 0xABCD;
    {
      std::ofstream blocker(content_root / "000000000000ABCD", std::ios::binary);
      REQUIRE(blocker.is_open());
    }
    rex::kernel::XCONTENT_AGGREGATE_DATA data{};
    data.title_id = kPackageTitleId;
    data.content_type = rex::kernel::XContentType::kSavedGame;
    data.SetFileName("blocked");

    const auto created = manager.CreateContent("blocked", kBlockedXuid, data);
    REQUIRE_FALSE(created);
    CHECK(rex::kernel::ToXResult(created.error()) == rex::kernel::X_ERROR_ACCESS_DENIED);
    const auto header = manager.WriteContentHeaderFile(kBlockedXuid, data);
    REQUIRE_FALSE(header);
    CHECK(rex::kernel::ToXResult(header.error()) == rex::kernel::X_ERROR_ACCESS_DENIED);
    const auto thumbnail = manager.SetContentThumbnail(kBlockedXuid, data, {1, 2, 3});
    REQUIRE_FALSE(thumbnail);
    CHECK(rex::kernel::ToXResult(thumbnail.error()) == rex::kernel::X_ERROR_ACCESS_DENIED);
  });
}

REX_TEST_CASE("OnContentChanged runs once per change", "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    int changes = 0;
    {
      auto guard = manager.OnContentChanged([&changes] { ++changes; });
      auto installed = manager.InstallContent(CopyPackage(fixture, "package.bin"), kAnyTitle);
      REQUIRE(installed);
      CHECK(changes == 1);
      REQUIRE(manager.SetContentEnabled(*installed, false));
      CHECK(changes == 2);
      REQUIRE(manager.SetContentEnabled(*installed, false));
      CHECK(changes == 2);
      REQUIRE(manager.DeleteContent(0, *installed));
      CHECK(changes == 3);
    }
    REQUIRE(manager.InstallContent(CopyPackage(fixture, "package.bin"), kAnyTitle));
    CHECK(changes == 3);
  });
}

REX_TEST_CASE("InstallContent logs no line while it holds a leaf lock", "[xam][content]") {
#ifndef REXGLUE_LOCK_RANK_CHECKS
  SKIP("lock order is checked in debug builds only");
#endif
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path package = CopyPackage(fixture, "package.bin");
    ShortenFileTable(package);
    rex::log::LogCaptureSink sink;
    auto sink_guard = REX_LOGGER().AddSink(sink);
    g_violations = 0;
    auto previous = rex::platform::SetLockOrderHandler(&CountViolation);
    auto installed = manager.InstallContent(package, kAnyTitle);
    rex::platform::SetLockOrderHandler(previous);
    sink_guard.Reset();
    std::vector<rex::log::CapturedMessage> entries;
    sink.CopySince(0, entries);
    CHECK(std::ranges::any_of(entries, [](const rex::log::CapturedMessage& entry) {
      return entry.text.contains("directory blocks");
    }));
    REQUIRE(installed);
    CHECK(g_violations == 0);
    CHECK(manager.ListInstalledPackages(kPackageTitleId).size() == 1);
  });
}

REX_TEST_CASE("Two installs of the same package both finish and leave one copy", "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path package = CopyPackage(fixture, "package.bin");
    std::array<bool, 2> succeeded{};
    {
      std::array<std::jthread, 2> workers;
      for (size_t i = 0; i < workers.size(); ++i) {
        workers[i] = std::jthread([&, i] {
          succeeded[i] = static_cast<bool>(manager.InstallContent(package, kAnyTitle));
        });
      }
    }
    CHECK(succeeded[0]);
    CHECK(succeeded[1]);
    CHECK(manager.ListInstalledPackages(kPackageTitleId).size() == 1);
  });
}

REX_TEST_CASE("A call that reads the content folders waits for an install in progress",
              "[xam][content]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path package = CopyPackage(fixture, "package.bin");
    ShortenFileTable(package);
    HoldingSink sink;
    auto sink_guard = REX_LOGGER().AddSink(sink);
    bool installed = false;
    size_t listed = 0;
    std::atomic<bool> reader_done{false};
    {
      std::jthread installer(
          [&] { installed = static_cast<bool>(manager.InstallContent(package, kAnyTitle)); });
      REQUIRE(sink.WaitHeld());
      std::jthread reader([&] {
        listed = manager.ListInstalledPackages(kPackageTitleId).size();
        reader_done = true;
      });
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      CHECK_FALSE(reader_done);
      sink.Release();
    }
    sink_guard.Reset();
    CHECK(installed);
    CHECK(listed == 1);
  });
}

REX_TEST_CASE("InstallContentFolder installs the title's add-ons in place once",
              "[xam][content]") {
  using Outcome = rex::xam::FolderInstallEntry::Outcome;
  constexpr auto kAddOn = rex::kernel::XContentType::kMarketplaceContent;
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path folder = fixture.GetRoot() / "packages";
    WritePackage(folder / "a_own", kPackageTitleId, kAddOn, 0x10);
    WritePackage(folder / "nested" / "b_own", kPackageTitleId, kAddOn, 0x20);
    WritePackage(folder / "c_other", kPackageTitleId + 1, kAddOn, 0x30);
    WritePackage(folder / "d_save", kPackageTitleId, rex::kernel::XContentType::kSavedGame, 0x40);
    // Types the folder does not install, though a list of types to leave out could miss them.
    WritePackage(folder / "f_theme", kPackageTitleId, rex::kernel::XContentType::kTheme, 0x70);
    WritePackage(folder / "g_arcade", kPackageTitleId, rex::kernel::XContentType::kArcadeTitle,
                 0x71);
    WritePackage(folder / "e_taken", kPackageTitleId, kAddOn, 0x50);
    {
      std::ofstream text(folder / "readme.txt");
      text << "not a package";
    }

    // A package folder the title made itself, under the name the folder's e_taken would get.
    rex::kernel::XCONTENT_AGGREGATE_DATA taken{};
    taken.title_id = kPackageTitleId;
    taken.content_type = kAddOn;
    taken.SetFileName(ContentIdName(0x50));
    REQUIRE(manager.CreateContent("taken", 0, taken));
    REQUIRE(manager.CloseContent("taken"));
    const std::filesystem::path taken_folder = FindTreeFolder(fixture, ContentIdName(0x50));
    REQUIRE_FALSE(taken_folder.empty());
    {
      std::ofstream kept(taken_folder / "kept.bin", std::ios::binary);
      kept << "title data";
    }

    const auto first = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(first.size() == 7);
    CHECK(first[0].path == folder / "a_own");
    CHECK(first[0].outcome == Outcome::kInstalled);
    CHECK(first[1].outcome == Outcome::kSkipped);  // c_other, another title
    CHECK(first[2].outcome == Outcome::kSkipped);  // d_save, not an add-on
    CHECK(first[3].outcome == Outcome::kSkipped);  // e_taken, the title's folder
    CHECK(first[4].outcome == Outcome::kSkipped);  // f_theme, not an add-on
    CHECK(first[5].outcome == Outcome::kSkipped);  // g_arcade, not an add-on
    CHECK(first[6].path == folder / "nested" / "b_own");
    CHECK(first[6].outcome == Outcome::kInstalled);
    CHECK(std::filesystem::exists(taken_folder / "kept.bin"));

    const auto packages = manager.ListInstalledPackages(kPackageTitleId);
    REQUIRE(packages.size() == 2);
    CHECK(packages[0].data.GetFileName() == ContentIdName(0x10));
    CHECK(packages[0].in_place);
    CHECK(packages[1].data.GetFileName() == ContentIdName(0x20));
    CHECK_FALSE(HasFileNamed(fixture.GetRoot(), "a.txt"));
    CHECK(manager.ListInstalledPackages(kPackageTitleId + 1).empty());
    REQUIRE(manager.OpenContent("dlc", 0, packages[0].data));
    CHECK(c.GetRuntime().GetFileSystem().Stat("dlc:\\a.txt"));
    REQUIRE(manager.CloseContent("dlc"));

    const auto second = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(second.size() == 7);
    CHECK(second[0].outcome == Outcome::kAlreadyInstalled);
    CHECK(second[6].outcome == Outcome::kAlreadyInstalled);
    CHECK(manager.ListInstalledPackages(kPackageTitleId).size() == 2);
    CHECK(std::filesystem::exists(taken_folder / "kept.bin"));

    CHECK(manager.InstallContentFolder(fixture.GetRoot() / "missing", kPackageTitleId).empty());
  });
}

REX_TEST_CASE("InstallContentFolder names packages by content ID whatever the files are called",
              "[xam][content]") {
  using Outcome = rex::xam::FolderInstallEntry::Outcome;
  constexpr auto kAddOn = rex::kernel::XContentType::kMarketplaceContent;
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path folder = fixture.GetRoot() / "tree";
    const std::filesystem::path one = folder / std::filesystem::path(u8"Pack – one") / "inner";
    const std::filesystem::path two = folder / std::filesystem::path(u8"Pack – two");
    const std::string long_name(100, 'L');
    WritePackage(one / "SAME", kPackageTitleId, kAddOn, 0x10);
    WritePackage(two / "SAME", kPackageTitleId, kAddOn, 0x10);
    WritePackage(two / "UPDATE", kPackageTitleId, rex::kernel::XContentType::kInstaller, 0x20);
    WritePackage(two / long_name, kPackageTitleId, kAddOn, 0x30);
    WritePackage(two / "case", kPackageTitleId, kAddOn, 0x40);
    WritePackage(two / "CASE", kPackageTitleId, kAddOn, 0x50);
    {
      std::ofstream junk(folder / ".DS_Store", std::ios::binary);
      junk << "not a package";
    }

    const auto entries = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(entries.size() == 6);
    std::map<std::string, Outcome> by_file;
    for (const auto& entry : entries) {
      by_file[rex::string::PathToUTF8(entry.path.lexically_relative(folder))] = entry.outcome;
    }
    CHECK(by_file[rex::string::PathToUTF8(std::filesystem::path(u8"Pack – one/inner/SAME"))] ==
          Outcome::kInstalled);
    CHECK(by_file[rex::string::PathToUTF8(std::filesystem::path(u8"Pack – two/SAME"))] ==
          Outcome::kSkipped);
    CHECK(by_file[rex::string::PathToUTF8(std::filesystem::path(u8"Pack – two/UPDATE"))] ==
          Outcome::kSkipped);
    CHECK(by_file[rex::string::PathToUTF8(std::filesystem::path(u8"Pack – two") / long_name)] ==
          Outcome::kInstalled);
    CHECK(by_file[rex::string::PathToUTF8(std::filesystem::path(u8"Pack – two/case"))] ==
          Outcome::kInstalled);
    CHECK(by_file[rex::string::PathToUTF8(std::filesystem::path(u8"Pack – two/CASE"))] ==
          Outcome::kInstalled);
    const auto packages = manager.ListInstalledPackages(kPackageTitleId);
    REQUIRE(packages.size() == 4);
    for (const auto& package : packages) {
      CHECK(package.in_place);
      CHECK(package.data.GetFileName().size() == 40);
      REQUIRE(manager.OpenContent("dlc", 0, package.data));
      CHECK(c.GetRuntime().GetFileSystem().Stat("dlc:\\a.txt"));
      REQUIRE(manager.CloseContent("dlc"));
    }
    const auto again = manager.InstallContentFolder(folder, kPackageTitleId);
    CHECK(std::ranges::count(again, Outcome::kAlreadyInstalled,
                             &rex::xam::FolderInstallEntry::outcome) == 4);
  });
}

REX_TEST_CASE("InstallContentFolder follows a moved, replaced or deleted package",
              "[xam][content]") {
  using Outcome = rex::xam::FolderInstallEntry::Outcome;
  constexpr auto kAddOn = rex::kernel::XContentType::kMarketplaceContent;
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path folder = fixture.GetRoot() / "moving";
    const auto opens = [&](const rex::kernel::XCONTENT_AGGREGATE_DATA& data) {
      if (!manager.OpenContent("dlc", 0, data)) {
        return false;
      }
      const bool read = c.GetRuntime().GetFileSystem().Stat("dlc:\\a.txt").has_value();
      REQUIRE(manager.CloseContent("dlc"));
      return read;
    };
    WritePackage(folder / "pack", kPackageTitleId, kAddOn, 0x10);
    REQUIRE(manager.InstallContentFolder(folder, kPackageTitleId)[0].outcome ==
            Outcome::kInstalled);

    // Moved into a subfolder: installed again from its new place.
    std::filesystem::create_directories(folder / "sub");
    std::filesystem::rename(folder / "pack", folder / "sub" / "pack");
    auto moved = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(moved.size() == 1);
    CHECK(moved[0].outcome == Outcome::kInstalled);
    auto packages = manager.ListInstalledPackages(kPackageTitleId);
    REQUIRE(packages.size() == 1);
    CHECK(opens(packages[0].data));

    // Replaced by another package: the new one is installed, the old one removed.
    WritePackage(folder / "sub" / "pack", kPackageTitleId, kAddOn, 0x60);
    auto replaced = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(replaced.size() == 1);
    CHECK(replaced[0].outcome == Outcome::kInstalled);
    packages = manager.ListInstalledPackages(kPackageTitleId);
    REQUIRE(packages.size() == 1);
    CHECK(packages[0].data.GetFileName() == ContentIdName(0x60));
    CHECK(opens(packages[0].data));

    // Two copies, the first deleted: installed again from the second.
    WritePackage(folder / "z_copy", kPackageTitleId, kAddOn, 0x60);
    auto copies = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(copies.size() == 2);
    CHECK(copies[0].outcome == Outcome::kAlreadyInstalled);
    CHECK(copies[1].outcome == Outcome::kSkipped);
    std::filesystem::remove(folder / "sub" / "pack");
    auto second = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(second.size() == 1);
    CHECK(second[0].outcome == Outcome::kInstalled);
    packages = manager.ListInstalledPackages(kPackageTitleId);
    REQUIRE(packages.size() == 1);
    CHECK(opens(packages[0].data));

    // Deleted: the install is removed, the folder's other files stay.
    std::filesystem::remove(folder / "z_copy");
    CHECK(manager.InstallContentFolder(folder, kPackageTitleId).empty());
    CHECK(manager.ListInstalledPackages(kPackageTitleId).empty());
  });
}

REX_TEST_CASE("InstallContentFolder reports failures and leaves nothing half installed",
              "[xam][content]") {
  using Outcome = rex::xam::FolderInstallEntry::Outcome;
  constexpr auto kAddOn = rex::kernel::XContentType::kMarketplaceContent;
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path folder = fixture.GetRoot() / "failing";
    // An SVOD package fails and does not stop a STFS copy of the same package.
    WritePackage(folder / "a_svod", kPackageTitleId, kAddOn, 0x10,
                 rex::filesystem::XContentVolumeType::kSVOD);
    WritePackage(folder / "b_stfs", kPackageTitleId, kAddOn, 0x10);
    auto entries = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(entries.size() == 2);
    CHECK(entries[0].outcome == Outcome::kFailed);
    CHECK(entries[1].outcome == Outcome::kInstalled);

    // A manifest that cannot be written: no folder, header or manifest is left.
    const std::filesystem::path headers =
        FindTreeFolder(fixture, "Headers") / std::format("{:08X}", static_cast<rex::u32>(kAddOn));
    REQUIRE(std::filesystem::is_directory(headers));
    std::filesystem::create_directories(headers / (ContentIdName(0x20) + ".package.toml"));
    WritePackage(folder / "c_blocked", kPackageTitleId, kAddOn, 0x20);
    entries = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(entries.size() == 3);
    CHECK(entries[2].outcome == Outcome::kFailed);
    CHECK(FindTreeFolder(fixture, ContentIdName(0x20)).empty());
    CHECK_FALSE(std::filesystem::exists(headers / (ContentIdName(0x20) + ".header")));
    std::filesystem::remove(headers / (ContentIdName(0x20) + ".package.toml"));
    entries = manager.InstallContentFolder(folder, kPackageTitleId);
    CHECK(entries[2].outcome == Outcome::kInstalled);

    // A folder that cannot be read installs nothing and says why (root reads every folder).
    const std::filesystem::path closed = fixture.GetRoot() / "closed";
    WritePackage(closed / "pack", kPackageTitleId, kAddOn, 0x30);
    if (geteuid() != 0) {
      std::filesystem::permissions(closed, std::filesystem::perms::none);
      rex::log::LogCaptureSink sink;
      auto sink_guard = REX_LOGGER().AddSink(sink);
      const auto unread = manager.InstallContentFolder(closed, kPackageTitleId);
      sink_guard.Reset();
      std::filesystem::permissions(closed, std::filesystem::perms::owner_all);
      CHECK(unread.empty());
      std::vector<rex::log::CapturedMessage> lines;
      sink.CopySince(0, lines);
      CHECK(std::ranges::any_of(lines, [](const rex::log::CapturedMessage& line) {
        return line.text.contains("is not read");
      }));
    }

    // The running title, when there is none, installs nothing.
    const size_t before = manager.ListInstalledPackages(kPackageTitleId).size();
    if (!c.GetRuntime().GetModuleRegistry().GetExecutable()) {
      CHECK(manager.InstallContentFolder(closed).empty());
    }
    CHECK(manager.ListInstalledPackages(kPackageTitleId).size() == before);
  });
}

REX_TEST_CASE("InstallContentFolder removes installs whose file now holds something else",
              "[xam][content]") {
  using Outcome = rex::xam::FolderInstallEntry::Outcome;
  constexpr auto kAddOn = rex::kernel::XContentType::kMarketplaceContent;
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path folder = fixture.GetRoot() / "overwritten";
    const auto names = [&] {
      std::vector<std::string> list;
      for (const auto& package : manager.ListInstalledPackages(kPackageTitleId)) {
        list.push_back(package.data.GetFileName());
      }
      std::ranges::sort(list);
      return list;
    };
    WritePackage(folder / "a", kPackageTitleId, kAddOn, 0x10);
    WritePackage(folder / "b", kPackageTitleId, kAddOn, 0x20);
    WritePackage(folder / "c", kPackageTitleId, kAddOn, 0x30);
    WritePackage(folder / "d", kPackageTitleId, kAddOn, 0x40);
    WritePackage(folder / "e", kPackageTitleId, kAddOn, 0x50);
    REQUIRE(manager.InstallContentFolder(folder, kPackageTitleId).size() == 5);
    REQUIRE(names().size() == 5);

    // b becomes a copy of a, c a title update, d another title's add-on, e not a package.
    WritePackage(folder / "b", kPackageTitleId, kAddOn, 0x10);
    WritePackage(folder / "c", kPackageTitleId, rex::kernel::XContentType::kInstaller, 0x30);
    WritePackage(folder / "d", kPackageTitleId + 1, kAddOn, 0x40);
    {
      std::ofstream text(folder / "e", std::ios::trunc);
      text << "not a package";
    }
    const auto entries = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(entries.size() == 4);
    CHECK(entries[0].outcome == Outcome::kAlreadyInstalled);
    CHECK(entries[1].outcome == Outcome::kSkipped);
    CHECK(entries[2].outcome == Outcome::kSkipped);
    CHECK(entries[3].outcome == Outcome::kSkipped);
    CHECK(names() == std::vector<std::string>{ContentIdName(0x10)});
  });
}

REX_TEST_CASE("InstallContentFolder keeps one install of a package installed under another name",
              "[xam][content]") {
  using Outcome = rex::xam::FolderInstallEntry::Outcome;
  constexpr auto kAddOn = rex::kernel::XContentType::kMarketplaceContent;
  constexpr rex::xam::InstallOptions kInPlace{
      .require_running_title = false, .extract = false, .file_name = {}};
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path folder = fixture.GetRoot() / "renamed";
    const std::filesystem::path elsewhere = fixture.GetRoot() / "elsewhere";
    // As an older version of this function left them: two copies of one package under their file
    // names, and a title update installed in place.
    WritePackage(folder / "a_first", kPackageTitleId, kAddOn, 0x10);
    WritePackage(folder / "b_second", kPackageTitleId, kAddOn, 0x10);
    WritePackage(folder / "c_update", kPackageTitleId, rex::kernel::XContentType::kInstaller,
                 0x20);
    REQUIRE(manager.InstallContent(folder / "a_first", kInPlace));
    REQUIRE(manager.InstallContent(folder / "b_second", kInPlace));
    REQUIRE(manager.InstallContent(folder / "c_update", kInPlace));
    // A title update installed in place under a name folder installs never get, by a tool.
    WritePackage(folder / "e_update", kPackageTitleId, rex::kernel::XContentType::kInstaller,
                 0x21);
    REQUIRE(manager.InstallContent(folder / "e_update", {.require_running_title = false,
                                                        .extract = false,
                                                        .file_name = "tool_named"}));
    // An extracted install of a package that is in the folder too.
    WritePackage(elsewhere / "extracted", kPackageTitleId, kAddOn, 0x30);
    REQUIRE(manager.InstallContent(elsewhere / "extracted",
                                   {.require_running_title = false, .extract = true,
                                    .file_name = {}}));
    WritePackage(folder / "d_extracted_too", kPackageTitleId, kAddOn, 0x30);
    // An in place install of a file outside the folder.
    WritePackage(elsewhere / "outside", kPackageTitleId, kAddOn, 0x40);
    REQUIRE(manager.InstallContent(elsewhere / "outside", kInPlace));
    REQUIRE(manager.ListInstalledPackages(kPackageTitleId).size() == 6);

    for (int pass = 0; pass < 2; ++pass) {
      const auto entries = manager.InstallContentFolder(folder, kPackageTitleId);
      REQUIRE(entries.size() == 5);
      CHECK(entries[0].outcome == Outcome::kAlreadyInstalled);  // a_first, under its old name
      CHECK(entries[1].outcome == Outcome::kSkipped);           // b_second, the same package
      CHECK(entries[2].outcome == Outcome::kSkipped);           // c_update, not an add-on
      CHECK(entries[3].outcome == Outcome::kAlreadyInstalled);  // d_extracted_too
      CHECK(entries[4].outcome == Outcome::kSkipped);           // e_update, not an add-on
      std::map<std::string, bool> installed;
      for (const auto& package : manager.ListInstalledPackages(kPackageTitleId)) {
        installed[package.data.GetFileName()] = package.in_place;
      }
      CHECK(installed == std::map<std::string, bool>{{"a_first", true},
                                                     {"extracted", false},
                                                     {"outside", true},
                                                     {"tool_named", true}});
    }
  });
}

REX_TEST_CASE("InstallContentFolder installs a package again when its license mask changes",
              "[xam][content]") {
  using Outcome = rex::xam::FolderInstallEntry::Outcome;
  constexpr auto kAddOn = rex::kernel::XContentType::kMarketplaceContent;
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path folder = fixture.GetRoot() / "licensed";
    WritePackage(folder / "pack", kPackageTitleId, kAddOn, 0x10,
                 rex::filesystem::XContentVolumeType::kSTFS, 0x1);
    REQUIRE(manager.InstallContentFolder(folder, kPackageTitleId)[0].outcome ==
            Outcome::kInstalled);
    REQUIRE(manager.ListInstalledPackages(kPackageTitleId)[0].info.license_mask == 0x1);
    WritePackage(folder / "pack", kPackageTitleId, kAddOn, 0x10,
                 rex::filesystem::XContentVolumeType::kSTFS, 0x6);
    const auto entries = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].outcome == Outcome::kInstalled);
    const auto packages = manager.ListInstalledPackages(kPackageTitleId);
    REQUIRE(packages.size() == 1);
    CHECK(packages[0].info.license_mask == 0x6);
    CHECK(manager.InstallContentFolder(folder, kPackageTitleId)[0].outcome ==
          Outcome::kAlreadyInstalled);
  });
}

// Sets license_mask in every package manifest under root, as an older rule would have written it.
void SetManifestMasks(const std::filesystem::path& root, rex::u32 mask) {
  for (const auto& file : std::filesystem::recursive_directory_iterator(root)) {
    const std::string name = file.path().filename().string();
    if (!file.is_regular_file() || !name.ends_with(".package.toml")) {
      continue;
    }
    std::ifstream in(file.path());
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    const size_t at = text.find("license_mask = ");
    REQUIRE(at != std::string::npos);
    const size_t end = text.find('\n', at);
    text.replace(at, end - at, std::format("license_mask = {}", mask));
    std::ofstream(file.path(), std::ios::trunc) << text;
  }
}

REX_TEST_CASE("InstallContentFolder takes a package's new license mask after a rule change",
              "[xam][content][license]") {
  using Outcome = rex::xam::FolderInstallEntry::Outcome;
  constexpr auto kAddOn = rex::kernel::XContentType::kMarketplaceContent;
  constexpr rex::u64 kAnyone = 0xFFFFFFFFFFFFFFFFull;
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    // An in place install made when this pack's flags 0 entry did not count: installed again.
    const std::filesystem::path folder = fixture.GetRoot() / "made_up";
    WritePackage(folder / "pack", kPackageTitleId, kAddOn, 0x71);
    WriteLicenses(folder / "pack", {{kAnyone, 0x1, 0x0}});
    REQUIRE(manager.InstallContentFolder(folder, kPackageTitleId)[0].outcome ==
            Outcome::kInstalled);
    SetManifestMasks(fixture.GetRoot(), 0);
    REQUIRE(manager.ListInstalledPackages(kPackageTitleId)[0].info.license_mask == 0x0);
    auto entries = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].outcome == Outcome::kInstalled);
    CHECK(entries[0].reason == "its license mask was 00000000");
    auto packages = manager.ListInstalledPackages(kPackageTitleId);
    REQUIRE(packages.size() == 1);
    CHECK(packages[0].info.license_mask == 0x1);
    const auto opened = manager.OpenContent("dlc", 0, packages[0].data);
    REQUIRE(opened);
    CHECK(*opened == 0x1);
    REQUIRE(manager.CloseContent("dlc"));
    REQUIRE(manager.DeleteContent(0, packages[0].data));

    // An extracted install keeps its mask; the folder install says so. Only the manifest gets the
    // old mask here (the warning reads it); the header file keeps 1.
    REQUIRE(manager.InstallContent(folder / "pack", kAnyTitle));
    SetManifestMasks(fixture.GetRoot(), 0);
    entries = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].outcome == Outcome::kAlreadyInstalled);
    CHECK(entries[0].reason.find("keeps license mask 00000000") != std::string::npos);
  });
}

REX_TEST_CASE("A package's license mask is the OR of every entry's bits, whatever its flags",
              "[xam][content][license]") {
  constexpr auto kAddOn = rex::kernel::XContentType::kMarketplaceContent;
  constexpr rex::u64 kAnyone = 0xFFFFFFFFFFFFFFFFull;    // Unrestricted licensee.
  constexpr rex::u64 kProfile = 0x0009000000000001ull;   // A made-up profile licensee.
  struct Case {
    const char* name;
    std::initializer_list<LicenseEntry> entries;
    rex::u32 mask;
  };
  const Case cases[] = {
      {"no entries", {}, 0x0},
      {"bits, flags 0", {{kAnyone, 0x1, 0x0}}, 0x1},
      {"bits, flags 1", {{kAnyone, 0x1, 0x1}}, 0x1},
      {"no bits, flags 0", {{kAnyone, 0x0, 0x0}}, 0x0},
      {"no bits, flags 1", {{kAnyone, 0x0, 0x1}}, 0x0},
      {"bits of several entries", {{kAnyone, 0x2, 0x1}, {kProfile, 0x4, 0x0}}, 0x6},
      {"bits, flags 1, then the same bits with flags 0", {{kAnyone, 0x1, 0x1}, {kAnyone, 0x1, 0x0}},
       0x1},
  };
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path path = fixture.GetRoot() / "made_up" / "pack";
    for (const Case& test : cases) {
      INFO(test.name);
      WritePackage(path, kPackageTitleId, kAddOn, 0x51);
      WriteLicenses(path, test.entries);
      const auto info = manager.InspectPackage(path);
      REQUIRE(info);
      CHECK(info->license_mask == test.mask);
    }
  });
}

namespace {

// Opens content through XamContentCreateInternal (OPEN_EXISTING unless told otherwise) and returns
// the license mask it gave back, or nullopt when the call failed. The content stays open under root.
std::optional<rex::u32> OpenThroughXam(Caller& c, const rex::kernel::XCONTENT_AGGREGATE_DATA& data,
                                       std::string_view root, rex::u32 flags = 3) {
  const rex::u32 guest_data = rex::test::CopyToGuest(
      c, std::span<const rex::u8>(reinterpret_cast<const rex::u8*>(&data), sizeof(data)));
  const rex::u32 disposition = c.Alloc(4);
  const rex::u32 license = c.Alloc(4);
  c.Store32(license, 0xDEADBEEF);
  if (c.XAM("XamContentCreateInternal",
            {c.AllocString(root), guest_data, flags, disposition, license, 0, 0, 0}) != 0) {
    return std::nullopt;
  }
  return c.Load32(license);
}

}  // namespace

REX_TEST_CASE("An add-on open is licensed by default; kernel.content_license_mask 0 keeps the table",
              "[xam][content][license]") {
  constexpr auto kAddOn = rex::kernel::XContentType::kMarketplaceContent;
  constexpr rex::u64 kAnyone = 0xFFFFFFFFFFFFFFFFull;
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    // Two made-up add-ons: one licensed by an entry with flags 0, one with no license bits.
    const std::filesystem::path folder = fixture.GetRoot() / "made_up";
    WritePackage(folder / "licensed", kPackageTitleId, kAddOn, 0x61);
    WriteLicenses(folder / "licensed", {{kAnyone, 0x1, 0x0}});
    WritePackage(folder / "unlicensed", kPackageTitleId, kAddOn, 0x62);
    WriteLicenses(folder / "unlicensed", {{kAnyone, 0x0, 0x0}});
    auto licensed = manager.InstallContent(folder / "licensed", kAnyTitleInPlace);
    auto unlicensed = manager.InstallContent(folder / "unlicensed", kAnyTitleInPlace);
    REQUIRE(licensed);
    REQUIRE(unlicensed);

    auto& setting = *REX_SETTINGS().Find("kernel.content_license_mask").value();
    const rex::u32 title_mask = c.Alloc(4);
    // By default every add-on is licensed (all bits); the title's own mask stays
    // kernel.license_mask (0).
    CHECK(setting.GetLayer() == rex::SettingLayer::kDefault);
    CHECK(OpenThroughXam(c, *licensed, "dlc1") == std::optional<rex::u32>(0xFFFFFFFF));
    CHECK(OpenThroughXam(c, *unlicensed, "dlc2") == std::optional<rex::u32>(0xFFFFFFFF));
    REQUIRE(c.XAM("XamContentGetLicenseMask", {title_mask, 0}) == 0);
    CHECK(c.Load32(title_mask) == 0x0);
    REQUIRE(manager.CloseContent("dlc1"));
    REQUIRE(manager.CloseContent("dlc2"));

    // 0 turns the forcing off: each add-on gets its package's own mask, the title
    // kernel.license_mask (0).
    const rex::ScopeGuard reset_setting(
        [] { (void)REX_SETTINGS().Reset("kernel.content_license_mask"); });
    REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "kernel.content_license_mask", "0"));
    CHECK(OpenThroughXam(c, *licensed, "dlc1") == std::optional<rex::u32>(0x1));
    CHECK(OpenThroughXam(c, *unlicensed, "dlc2") == std::optional<rex::u32>(0x0));
    REQUIRE(c.XAM("XamContentGetLicenseMask", {title_mask, 0}) == 0);
    CHECK(c.Load32(title_mask) == 0x0);
    REQUIRE(manager.CloseContent("dlc1"));
    REQUIRE(manager.CloseContent("dlc2"));

    // A title default (the title layer) grants only its bits, to add-ons only.
    REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "kernel.content_license_mask", "6"));
    CHECK(OpenThroughXam(c, *licensed, "dlc1") == std::optional<rex::u32>(0x7));
    CHECK(OpenThroughXam(c, *unlicensed, "dlc2") == std::optional<rex::u32>(0x6));
    REQUIRE(c.XAM("XamContentGetLicenseMask", {title_mask, 0}) == 0);
    CHECK(c.Load32(title_mask) == 0x0);
    REQUIRE(manager.CloseContent("dlc1"));
    REQUIRE(manager.CloseContent("dlc2"));

    // kernel.license_mask is the title's own mask only: the title gets exactly its bits whatever
    // the add-on forcing is, and add-on opens never get them.
    const rex::ScopeGuard reset_title_mask(
        [] { (void)REX_SETTINGS().Reset("kernel.license_mask"); });
    REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "kernel.license_mask", "8"));
    REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "kernel.content_license_mask", "0"));
    CHECK(OpenThroughXam(c, *licensed, "dlc1") == std::optional<rex::u32>(0x1));
    CHECK(OpenThroughXam(c, *unlicensed, "dlc2") == std::optional<rex::u32>(0x0));
    REQUIRE(c.XAM("XamContentGetLicenseMask", {title_mask, 0}) == 0);
    CHECK(c.Load32(title_mask) == 0x8);
    REQUIRE(manager.CloseContent("dlc1"));
    REQUIRE(manager.CloseContent("dlc2"));
    REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "kernel.content_license_mask",
                                   "4294967295"));
    REQUIRE(c.XAM("XamContentGetLicenseMask", {title_mask, 0}) == 0);
    CHECK(c.Load32(title_mask) == 0x8);
    (void)REX_SETTINGS().Reset("kernel.license_mask");

    // Content that is not an add-on is not licensed: a saved game opens with mask 0.
    rex::kernel::XCONTENT_AGGREGATE_DATA save{};
    save.device_id = 1;
    save.content_type = rex::kernel::XContentType::kSavedGame;
    save.SetFileName("made_up_save");
    save.xuid = rex::xam::CurrentXAM().GetUserProfile().GetXUID();
    save.title_id = kPackageTitleId;
    REQUIRE(OpenThroughXam(c, save, "save", 1) == std::optional<rex::u32>(0x0));  // CREATE_NEW
    REQUIRE(manager.CloseContent("save"));
    CHECK(OpenThroughXam(c, save, "save") == std::optional<rex::u32>(0x0));
    REQUIRE(manager.CloseContent("save"));
  });
}

REX_TEST_CASE("InstallContentFolder leaves an install of a file outside the folder as it is",
              "[xam][content]") {
  using Outcome = rex::xam::FolderInstallEntry::Outcome;
  constexpr auto kAddOn = rex::kernel::XContentType::kMarketplaceContent;
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path folder = fixture.GetRoot() / "folder";
    const std::filesystem::path elsewhere = fixture.GetRoot() / "elsewhere";
    WritePackage(elsewhere / "outside", kPackageTitleId, kAddOn, 0x40);
    REQUIRE(manager.InstallContent(
        elsewhere / "outside",
        {.require_running_title = false, .extract = false, .file_name = {}}));
    WritePackage(folder / "copy", kPackageTitleId, kAddOn, 0x40);
    const auto entries = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].outcome == Outcome::kAlreadyInstalled);

    // The folder's copy goes: the install still reads its own file.
    std::filesystem::remove(folder / "copy");
    CHECK(manager.InstallContentFolder(folder, kPackageTitleId).empty());
    const auto packages = manager.ListInstalledPackages(kPackageTitleId);
    REQUIRE(packages.size() == 1);
    CHECK(packages[0].data.GetFileName() == "outside");
    REQUIRE(manager.OpenContent("dlc", 0, packages[0].data));
    CHECK(c.GetRuntime().GetFileSystem().Stat("dlc:\\a.txt"));
    REQUIRE(manager.CloseContent("dlc"));
  });
}

REX_TEST_CASE("InstallContentFolder keeps the install of a file it cannot open now",
              "[xam][content]") {
  using Outcome = rex::xam::FolderInstallEntry::Outcome;
  constexpr auto kAddOn = rex::kernel::XContentType::kMarketplaceContent;
  if (geteuid() == 0) {
    SKIP("root opens every file");
  }
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path folder = fixture.GetRoot() / "folder";
    WritePackage(folder / "pack", kPackageTitleId, kAddOn, 0x10);
    REQUIRE(manager.InstallContentFolder(folder, kPackageTitleId)[0].outcome ==
            Outcome::kInstalled);
    std::filesystem::permissions(folder / "pack", std::filesystem::perms::none);
    const auto closed = manager.InstallContentFolder(folder, kPackageTitleId);
    std::filesystem::permissions(folder / "pack", std::filesystem::perms::owner_read |
                                                      std::filesystem::perms::owner_write);
    CHECK(closed.empty());
    CHECK(manager.ListInstalledPackages(kPackageTitleId).size() == 1);
    const auto open = manager.InstallContentFolder(folder, kPackageTitleId);
    REQUIRE(open.size() == 1);
    CHECK(open[0].outcome == Outcome::kAlreadyInstalled);
  });
}

namespace {

// Copies the fixture package to path as a save of the fixture title owned by a made-up profile.
void WriteSavePackage(const std::filesystem::path& path,
                      rex::kernel::XContentType content_type = rex::kernel::XContentType::kSavedGame,
                      rex::u32 title_id = kPackageTitleId) {
  WritePackage(path, title_id, content_type, 1);
  std::fstream stream(path, std::ios::in | std::ios::out | std::ios::binary);
  rex::filesystem::XContentPackageHeader header;
  stream.read(reinterpret_cast<char*>(&header), sizeof(header));
  header.metadata.profile_id = 0xE000000011112222;
  stream.seekp(0);
  stream.write(reinterpret_cast<const char*>(&header), sizeof(header));
  REQUIRE(stream);
}

std::string ReadText(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void WriteText(const std::filesystem::path& path, std::string_view text) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << text;
}

using Outcome = rex::xam::SaveImportEntry::Outcome;

}  // namespace

REX_TEST_CASE("ImportSaves puts a save of another profile in the signed in profile's tree",
              "[xam][content][save]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path package = fixture.GetRoot() / "source" / "SLOT1";
    WriteSavePackage(package);

    const auto result = manager.ImportSaves(package, false, kPackageTitleId);
    REQUIRE(result.size() == 1);
    CHECK(result[0].outcome == Outcome::kImported);
    CHECK(result[0].info.profile_id == 0xE000000011112222);
    CHECK(result[0].backup.empty());
    CHECK(std::filesystem::exists(package));

    const std::filesystem::path folder = FindTreeFolder(fixture, "SLOT1");
    REQUIRE_FALSE(folder.empty());
    CHECK(folder.parent_path().filename() == "00000001");
    CHECK_FALSE(folder.parent_path().parent_path().parent_path().filename() == "E000000011112222");
    CHECK(CountEntries(folder) > 0);

    const auto listed = manager.ListContent(1, 0xB13EBABEBABEBABE,
                                            rex::kernel::XContentType::kSavedGame, kPackageTitleId);
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].GetFileName() == "SLOT1");
    CHECK(manager.HasContent(0xB13EBABEBABEBABE, listed[0]));
  });
}

REX_TEST_CASE("ImportSaves backs up the save it replaces", "[xam][content][save]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path package = fixture.GetRoot() / "source" / "SLOT1";
    WriteSavePackage(package);
    REQUIRE(manager.ImportSaves(package, false, kPackageTitleId).size() == 1);
    const std::filesystem::path folder = FindTreeFolder(fixture, "SLOT1");
    WriteText(folder / "progress.txt", "played here");

    const auto result = manager.ImportSaves(package, false, kPackageTitleId);
    REQUIRE(result.size() == 1);
    CHECK(result[0].outcome == Outcome::kImported);
    CHECK_FALSE(std::filesystem::exists(folder / "progress.txt"));
    REQUIRE_FALSE(result[0].backup.empty());
    CHECK(ReadText(result[0].backup / "progress.txt") == "played here");
    CHECK(std::filesystem::exists(result[0].backup.parent_path().parent_path() / "Headers" /
                                  "00000001" / "SLOT1.header"));
  });
}

REX_TEST_CASE("ImportSaves keeps the newest ten backups", "[xam][content][save]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path package = fixture.GetRoot() / "source" / "SLOT1";
    WriteSavePackage(package);
    std::filesystem::path backup;
    for (int i = 0; i < 13; ++i) {
      const auto result = manager.ImportSaves(package, false, kPackageTitleId);
      REQUIRE(result.size() == 1);
      backup = result[0].backup;
    }
    // backup is <title backups>/<time>/00000001/<name>.
    const std::filesystem::path title_backups = backup.parent_path().parent_path().parent_path();
    CHECK(std::distance(std::filesystem::directory_iterator(title_backups),
                        std::filesystem::directory_iterator()) == 10);
    CHECK(std::filesystem::exists(backup));
  });
}

REX_TEST_CASE("ImportSaves leaves the old save when the package is damaged",
              "[xam][content][save]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path drop = fixture.GetRoot() / "drop";
    WriteSavePackage(drop / "SLOT1");
    REQUIRE(manager.ImportSaves(drop / "SLOT1", false, kPackageTitleId).size() == 1);
    const std::filesystem::path folder = FindTreeFolder(fixture, "SLOT1");
    WriteText(folder / "progress.txt", "played here");
    // Cut off after the header: the files cannot be read.
    std::filesystem::resize_file(drop / "SLOT1", sizeof(rex::filesystem::XContentPackageHeader));

    const auto result = manager.ImportSaves(drop, true, kPackageTitleId);
    REQUIRE(result.size() == 1);
    CHECK(result[0].outcome == Outcome::kFailed);
    CHECK(ReadText(folder / "progress.txt") == "played here");
    CHECK(std::filesystem::exists(drop / "SLOT1"));
    const std::filesystem::path staging = FindTreeFolder(fixture, "staging");
    CHECK((staging.empty() || std::filesystem::is_empty(staging)));
  });
}

REX_TEST_CASE("ImportSaves skips what is not a save of the title", "[xam][content][save]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path drop = fixture.GetRoot() / "drop";
    WriteSavePackage(drop / "a" / "OTHER", rex::kernel::XContentType::kSavedGame, 0x52455832);
    WriteSavePackage(drop / "b" / "ADDON", rex::kernel::XContentType::kMarketplaceContent);
    WriteText(drop / "c" / "note.txt", "not a package");

    const auto result = manager.ImportSaves(drop, true, kPackageTitleId);
    REQUIRE(result.size() == 2);
    CHECK(result[0].outcome == Outcome::kSkipped);
    CHECK(result[1].outcome == Outcome::kSkipped);
    CHECK(std::filesystem::exists(drop / "a" / "OTHER"));
    CHECK(std::filesystem::exists(drop / "b" / "ADDON"));
    CHECK_FALSE(std::filesystem::exists(drop / "done"));
  });
}

REX_TEST_CASE("ImportSaves takes a drop folder package once", "[xam][content][save]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path drop = fixture.GetRoot() / "drop";
    WriteSavePackage(drop / "one" / "SLOT1");
    WriteSavePackage(drop / "two" / "slot1");

    const auto result = manager.ImportSaves(drop, true, kPackageTitleId);
    REQUIRE(result.size() == 2);
    CHECK(result[0].outcome == Outcome::kImported);
    CHECK(result[1].outcome == Outcome::kSkipped);
    // The second copy goes too: left, it would replace the save at the next launch.
    CHECK_FALSE(std::filesystem::exists(drop / "one" / "SLOT1"));
    CHECK_FALSE(std::filesystem::exists(drop / "two" / "slot1"));
    CHECK(HasFileNamed(drop / "done", "SLOT1"));
    CHECK(HasFileNamed(drop / "done", "slot1"));

    CHECK(manager.ImportSaves(drop, true, kPackageTitleId).empty());
    CHECK(manager.ImportSaves(fixture.GetRoot() / "no such folder", true, kPackageTitleId).empty());
  });
}

REX_TEST_CASE("ImportSaves never prunes the backup it has just made", "[xam][content][save]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path package = fixture.GetRoot() / "source" / "SLOT1";
    WriteSavePackage(package);
    REQUIRE(manager.ImportSaves(package, false, kPackageTitleId).size() == 1);
    // Backups stamped later than now, as a clock that has gone back leaves them.
    const std::filesystem::path first =
        manager.ImportSaves(package, false, kPackageTitleId)[0].backup;
    const std::filesystem::path title_backups = first.parent_path().parent_path().parent_path();
    for (int i = 0; i < 12; ++i) {
      std::filesystem::create_directories(title_backups / std::format("29990101-0000{:02}", i));
    }
    std::filesystem::create_directories(title_backups / "mine");

    const auto result = manager.ImportSaves(package, false, kPackageTitleId);
    REQUIRE(result.size() == 1);
    CHECK(std::filesystem::exists(result[0].backup));
    CHECK(std::filesystem::exists(title_backups / "mine"));
  });
}

REX_TEST_CASE("ImportSaves puts the old save back when it fails part way", "[xam][content][save]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path package = fixture.GetRoot() / "source" / "SLOT1";
    WriteSavePackage(package);
    REQUIRE(manager.ImportSaves(package, false, kPackageTitleId).size() == 1);
    const std::filesystem::path folder = FindTreeFolder(fixture, "SLOT1");
    WriteText(folder / "progress.txt", "played here");
    const std::filesystem::path headers =
        folder.parent_path().parent_path() / "Headers" / "00000001";
    const std::filesystem::path header = headers / "SLOT1.header";
    REQUIRE(std::filesystem::exists(header));

    // A header folder that takes no change fails the import after the old save has moved: at the
    // old header's move, then, without an old header, at the new header's write.
    for (const bool with_header : {true, false}) {
      if (!with_header) {
        std::filesystem::remove(header);
      }
      std::filesystem::permissions(headers, std::filesystem::perms::owner_write,
                                   std::filesystem::perm_options::remove);
      const auto result = manager.ImportSaves(package, false, kPackageTitleId);
      std::filesystem::permissions(headers, std::filesystem::perms::owner_write,
                                   std::filesystem::perm_options::add);
      REQUIRE(result.size() == 1);
      CHECK(result[0].outcome == Outcome::kFailed);
      CHECK(result[0].backup.empty());
      CHECK(ReadText(folder / "progress.txt") == "played here");
      CHECK(std::filesystem::exists(header) == with_header);
    }
  });
}

REX_TEST_CASE("ImportSaves does not retry a failed package once its save is in",
              "[xam][content][save]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const std::filesystem::path drop = fixture.GetRoot() / "drop";
    WriteSavePackage(drop / "a" / "SLOT1");
    std::filesystem::resize_file(drop / "a" / "SLOT1",
                                 sizeof(rex::filesystem::XContentPackageHeader));
    WriteSavePackage(drop / "b" / "SLOT1");

    const auto result = manager.ImportSaves(drop, true, kPackageTitleId);
    REQUIRE(result.size() == 2);
    CHECK(result[0].outcome == Outcome::kFailed);
    CHECK(result[1].outcome == Outcome::kImported);
    CHECK_FALSE(std::filesystem::exists(drop / "a" / "SLOT1"));
    CHECK(manager.ImportSaves(drop, true, kPackageTitleId).empty());
  });
}

