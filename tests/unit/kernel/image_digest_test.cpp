/**
 * @file        tests/unit/kernel/image_digest_test.cpp
 * @brief       Load compares the section digest of the game executable with the recompiled code
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>

#include <rex/kernel/module.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_runtime.h>

#include <rex/filesystem/stfs.h>
#include <rex/filesystem/xdbf.h>

#include "kernel/rexkernel_module.h"
#include "kernel/title_fixture.h"
#include "kernel/title_image.h"
#include "scoped_env.h"
#include "temp_folder.h"
#include "test_memory.h"

namespace {

using Digest = std::array<rex::u8, 0x14>;

Digest DigestFrom(rex::u8 first) {
  Digest digest{};
  for (size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<rex::u8>(first + i);
  }
  return digest;
}

std::string HexOf(const Digest& digest) {
  std::string text;
  for (const rex::u8 byte : digest) {
    text += std::format("{:02X}", byte);
  }
  return text;
}

struct DigestTitle {
  rex::test::TempFolder folder{"rex_image_digest_"};
  rex::test::KernelHost host{folder.path};

  DigestTitle() {
    rex::test::ReleaseTestMemory();
    rex::test::ResetTitleSettings();
    std::filesystem::create_directories(folder.path / "game");
    REQUIRE(rex::kernel::GetTitlePaths().game_root.Set(folder.path / "game"));
  }
  ~DigestTitle() {
    try {
      rex::test::ResetTitleSettings();
    } catch (const std::exception& error) {
      std::fprintf(stderr, "title settings reset failed, %s\n", error.what());
    }
  }

  void WriteImage(const Digest& digest) const {
    rex::test::WriteTitle(folder.path / "game", digest);
  }
};

/**
 * The running file system factory, except that reading a digest fails with an error that carries
 * no message, as a made-up failing read.
 */
class SilentFailureFiles final : public rex::filesystem::IFileSystemFactory {
 public:
  explicit SilentFailureFiles(rex::filesystem::IFileSystemFactory& real) : real_(real) {}

  std::unique_ptr<rex::filesystem::IFileSystem> Create() override { return real_.Create(); }
  rex::Result<std::unique_ptr<rex::filesystem::IXEXImage>> ParseXEX(
      std::span<const rex::u8> file) override {
    return real_.ParseXEX(file);
  }
  rex::Result<std::unique_ptr<rex::filesystem::IContainerImage>> OpenContainer(
      const std::filesystem::path& path) override {
    return real_.OpenContainer(path);
  }
  std::unique_ptr<rex::filesystem::IXDBFTitleData> OpenXDBF(const rex::u8* data,
                                                            size_t data_size) override {
    return real_.OpenXDBF(data, data_size);
  }
  rex::Result<rex::filesystem::PEInfo> ParsePE(std::span<const rex::u8> image) override {
    return real_.ParsePE(image);
  }
  std::optional<rex::filesystem::XEXOptHeaderEntry> FindXEXOptHeader(
      std::span<const rex::u8> header, rex::kernel::XEXHeaderKey key) override {
    return real_.FindXEXOptHeader(header, key);
  }
  rex::Result<rex::filesystem::XContentPackageHeader> ReadPackageHeader(
      std::span<const rex::u8> bytes) override {
    return real_.ReadPackageHeader(bytes);
  }
  rex::Result<rex::filesystem::XContentPackageHeader> ReadPackageHeader(
      const std::filesystem::path& path) override {
    return real_.ReadPackageHeader(path);
  }
  rex::Result<std::array<rex::u8, 0x14>> ReadImageDigest(
      rex::filesystem::IFileSystemProvider& source, std::string_view entry) override {
    return real_.ReadImageDigest(source, entry);
  }
  rex::Result<std::array<rex::u8, 0x14>> ReadImageDigest(rex::filesystem::IFileSystem&,
                                                         std::string_view) override {
    return rex::Err<std::array<rex::u8, 0x14>>(rex::ErrorCategory::kRuntime, "");
  }
  rex::filesystem::ImageDigestRead InspectImageDigest(rex::filesystem::IFileSystem&,
                                                      std::string_view) override {
    rex::filesystem::ImageDigestRead read;
    read.failed = rex::filesystem::ImageReadFailure::kExecutable;
    read.error = rex::Error{rex::ErrorCategory::kRuntime, ""};
    return read;
  }

 private:
  rex::filesystem::IFileSystemFactory& real_;
};

}  // namespace

REX_TEST_CASE_METHOD(DigestTitle, "Load refuses a game executable whose section digest differs",
                     "[kernel]") {
  const Digest file = DigestFrom(0x01);
  const Digest built = DigestFrom(0x41);
  WriteImage(file);
  rex::kernel::RecompiledModule title_code("test_code", rex::test::MakeTitleImage(nullptr, built));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto loaded = title.Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find(HexOf(file)) != std::string::npos);
  CHECK(loaded.error().message.find(HexOf(built)) != std::string::npos);
  CHECK_FALSE(title.IsLoaded());
}

REX_TEST_CASE_METHOD(DigestTitle,
                     "Load accepts a game executable with the section digest of the code",
                     "[kernel]") {
  const Digest digest = DigestFrom(0x01);
  WriteImage(digest);
  rex::kernel::RecompiledModule title_code("test_code", rex::test::MakeTitleImage(nullptr, digest));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto loaded = title.Load();
  INFO((loaded ? std::string() : loaded.error().message));
  REQUIRE(loaded);
  CHECK(title.IsLoaded());
}

REX_TEST_CASE_METHOD(DigestTitle, "Load compares nothing for code with no section digest",
                     "[kernel]") {
  WriteImage(DigestFrom(0x01));
  rex::kernel::RecompiledModule title_code("test_code", rex::test::MakeTitleImage());
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto loaded = title.Load();
  INFO((loaded ? std::string() : loaded.error().message));
  REQUIRE(loaded);
  CHECK(title.IsLoaded());
}

REX_TEST_CASE_METHOD(DigestTitle, "Load reports a missing executable before the digest",
                     "[kernel]") {
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, DigestFrom(0x01)));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto loaded = title.Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find("Entrypoint XEX game:\\default.xex was not found") !=
        std::string::npos);
}

REX_TEST_CASE_METHOD(
    DigestTitle, "Load fails when the game executable cannot be read and the code holds a digest",
    "[kernel]") {
  {
    std::ofstream file(folder.path / "game" / "default.xex", std::ios::binary);
    file << "0123456789abcdef";
  }
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, DigestFrom(0x01)));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto loaded = title.Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find("cannot be read") != std::string::npos);
  CHECK_FALSE(title.IsLoaded());
}

// ---- the module that does not match, kept for the app's game files screen ----

namespace {

/** The recompiled library that the a.xex module of these tests registers. */
void RegisterLibraryA(rex::kernel::IModuleRegistry& modules) {
  modules.RegisterRecompiledModule("a.xex", "a.xex", REX_TEST_RECOMPILED_A_NAME);
}

/** The digest the made-up library REX_TEST_RECOMPILED_A_NAME was built from. */
const Digest kLibraryDigest = DigestFrom(0x21);

void WriteModule(const std::filesystem::path& path, const Digest& digest) {
  rex::test::XEXSpec spec;
  spec.load_address = 0x8E000000;
  spec.page_size_4kb = false;
  spec.image = rex::test::BuildTitleImage();
  spec.section_digest = digest;
  const auto file = rex::test::BuildXEX(spec);
  std::ofstream(path, std::ios::binary)
      .write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

}  // namespace

REX_TEST_CASE_METHOD(DigestTitle,
                     "A missing title update patch is kept as the mismatch with both digests",
                     "[kernel]") {
  const Digest base = DigestFrom(0x01);
  const Digest updated = DigestFrom(0x61);
  WriteImage(base);
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, updated));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  REQUIRE_FALSE(title.Load());
  const auto& mismatch = title.GetImageMismatch();
  REQUIRE(mismatch);
  CHECK(mismatch->path == "game:\\default.xex");
  CHECK(mismatch->patch_path == "game:\\default.xexp");
  CHECK_FALSE(mismatch->patch_present);
  CHECK(mismatch->executable);
  CHECK(mismatch->file_digest == base);
  CHECK(mismatch->code_digest == updated);
  CHECK(mismatch->read_error.empty());
}

REX_TEST_CASE_METHOD(DigestTitle,
                     "The mismatch names the executable and its patch in the case found on disk",
                     "[kernel]") {
  const Digest updated = DigestFrom(0x61);
  WriteImage(DigestFrom(0x01));
  std::filesystem::rename(folder.path / "game" / "default.xex",
                          folder.path / "game" / "DEFAULT.XEX");
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, updated));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  REQUIRE_FALSE(title.Load());
  REQUIRE(title.GetImageMismatch());
  CHECK(title.GetImageMismatch()->path == "game:\\DEFAULT.XEX");
  // Not there: named after the executable, as title updates are.
  CHECK(title.GetImageMismatch()->patch_path == "game:\\DEFAULT.XEXp");

  rex::test::WriteDigestPatch(folder.path / "game" / "DEFAULT.XEX", DigestFrom(0x81));
  std::filesystem::rename(folder.path / "game" / "DEFAULT.XEXp",
                          folder.path / "game" / "Default.Xexp");
  REQUIRE_FALSE(title.Load());
  REQUIRE(title.GetImageMismatch());
  CHECK(title.GetImageMismatch()->patch_present);
  CHECK(title.GetImageMismatch()->patch_path == "game:\\Default.Xexp");
}

REX_TEST_CASE_METHOD(DigestTitle,
                     "The mismatch names the folders of the executable in the case found on disk",
                     "[kernel]") {
  const Digest updated = DigestFrom(0x61);
  REQUIRE(rex::kernel::GetTitlePaths().entry.Set(std::string("media\\bin\\default.xex")));
  rex::test::WriteTitle(folder.path / "game" / "MEDIA" / "Bin", DigestFrom(0x01));
  std::filesystem::rename(folder.path / "game" / "MEDIA" / "Bin" / "default.xex",
                          folder.path / "game" / "MEDIA" / "Bin" / "DEFAULT.XEX");
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, updated));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  REQUIRE_FALSE(title.Load());
  REQUIRE(title.GetImageMismatch());
  CHECK(title.GetImageMismatch()->path == "game:\\MEDIA\\Bin\\DEFAULT.XEX");
  CHECK(title.GetImageMismatch()->patch_path == "game:\\MEDIA\\Bin\\DEFAULT.XEXp");
}

REX_TEST_CASE_METHOD(DigestTitle,
                     "The title update patch makes the executable match, and clears the mismatch",
                     "[kernel]") {
  const Digest base = DigestFrom(0x01);
  const Digest updated = DigestFrom(0x61);
  WriteImage(base);
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, updated));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  REQUIRE_FALSE(title.Load());
  REQUIRE(title.GetImageMismatch());
  rex::test::WriteDigestPatch(folder.path / "game" / "default.xex", updated);
  const auto loaded = title.Load();
  INFO((loaded ? std::string() : loaded.error().message));
  REQUIRE(loaded);
  CHECK_FALSE(title.GetImageMismatch());
  title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
}

REX_TEST_CASE_METHOD(DigestTitle, "Another title update patch is kept as a present patch",
                     "[kernel]") {
  const Digest base = DigestFrom(0x01);
  const Digest updated = DigestFrom(0x61);
  const Digest other = DigestFrom(0x81);
  WriteImage(base);
  rex::test::WriteDigestPatch(folder.path / "game" / "default.xex", other);
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, updated));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto loaded = title.Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find(HexOf(other)) != std::string::npos);
  const auto& mismatch = title.GetImageMismatch();
  REQUIRE(mismatch);
  CHECK(mismatch->patch_present);
  CHECK(mismatch->file_digest == other);
  CHECK(mismatch->code_digest == updated);
}

REX_TEST_CASE_METHOD(DigestTitle,
                     "A title update patch made for another base loads when the digest matches",
                     "[kernel]") {
  const Digest base = DigestFrom(0x01);
  const Digest updated = DigestFrom(0x61);
  WriteImage(base);
  // A re-signed base with the same code: the patch names another signature, as the loader only
  // warns about, and still gives the digest the code was built from.
  rex::test::WriteDigestPatch(folder.path / "game" / "default.xex", updated, /*other_base=*/true);
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, updated));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto loaded = title.Load();
  INFO((loaded ? std::string() : loaded.error().message));
  REQUIRE(loaded);
  CHECK_FALSE(title.GetImageMismatch());
  title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
}

REX_TEST_CASE_METHOD(DigestTitle,
                     "A title update patch made for another base that does not match blames the "
                     "base",
                     "[kernel]") {
  const Digest base = DigestFrom(0x01);
  const Digest updated = DigestFrom(0x61);
  const Digest other = DigestFrom(0x81);
  WriteImage(base);
  rex::test::WriteDigestPatch(folder.path / "game" / "default.xex", other, /*other_base=*/true);
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, updated));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  {
    const auto loaded = title.Load();
    REQUIRE_FALSE(loaded);
    CHECK(loaded.error().message.find(HexOf(other)) != std::string::npos);
    const auto& mismatch = title.GetImageMismatch();
    REQUIRE(mismatch);
    CHECK(mismatch->patch_present);
    CHECK(mismatch->read_error.empty());
    CHECK(mismatch->file_digest == other);
    CHECK(mismatch->patch_base == rex::filesystem::PatchBase::kOtherBase);
    // The executable's own digest, for the app to tell which file is wrong.
    REQUIRE(mismatch->base_digest);
    CHECK(*mismatch->base_digest == base);
  }
  // A patch for this base names it.
  rex::test::WriteDigestPatch(folder.path / "game" / "default.xex", other);
  REQUIRE_FALSE(title.Load());
  REQUIRE(title.GetImageMismatch());
  CHECK(title.GetImageMismatch()->patch_base == rex::filesystem::PatchBase::kThisBase);
}

REX_TEST_CASE_METHOD(DigestTitle, "Each unreadable file of a digest read is named as the one that "
                                  "stopped it",
                     "[kernel]") {
  const Digest updated = DigestFrom(0x61);
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, updated));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto game = folder.path / "game";

  // A patch with no delta descriptor: applying it fails, and it is no patch.
  WriteImage(DigestFrom(0x01));
  rex::test::WriteDescriptorlessPatch(game / "default.xex");
  REQUIRE_FALSE(title.Load());
  REQUIRE(title.GetImageMismatch());
  CHECK(title.GetImageMismatch()->read_failure == rex::filesystem::ImageReadFailure::kApply);
  CHECK(title.GetImageMismatch()->patch_base == rex::filesystem::PatchBase::kNotAPatch);
  CHECK(title.GetImageMismatch()->read_error.find("no delta descriptor") != std::string::npos);

  // A patch too short to hold an XEX header: the patch is unreadable.
  std::ofstream(game / "default.xexp", std::ios::binary | std::ios::trunc) << "XEX2";
  REQUIRE_FALSE(title.Load());
  REQUIRE(title.GetImageMismatch());
  CHECK(title.GetImageMismatch()->read_failure == rex::filesystem::ImageReadFailure::kPatch);
  CHECK(title.GetImageMismatch()->patch_present);

  // A damaged executable with a good patch beside it: the executable is to blame.
  WriteImage(DigestFrom(0x01));
  rex::test::WriteDigestPatch(game / "default.xex", updated);
  {
    std::fstream damaged(game / "default.xex", std::ios::binary | std::ios::in | std::ios::out);
    damaged.seekp(0x8);  // The header size: past the end of the file.
    damaged.write("\x7F\xFF\xFF\xFF", 4);
  }
  REQUIRE_FALSE(title.Load());
  REQUIRE(title.GetImageMismatch());
  CHECK(title.GetImageMismatch()->read_failure == rex::filesystem::ImageReadFailure::kExecutable);
  CHECK(title.GetImageMismatch()->patch_present);
  CHECK(title.GetImageMismatch()->read_error.find("header size") != std::string::npos);
  CHECK_FALSE(title.GetImageMismatch()->base_digest);
}

REX_TEST_CASE_METHOD(DigestTitle, "A Load that fails for another reason keeps no mismatch",
                     "[kernel]") {
  // No executable: Load fails, but not on a digest.
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, DigestFrom(0x01)));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  WriteImage(DigestFrom(0x41));
  REQUIRE_FALSE(title.Load());
  REQUIRE(title.GetImageMismatch());
  std::filesystem::remove(folder.path / "game" / "default.xex");
  REQUIRE_FALSE(title.Load());
  CHECK_FALSE(title.GetImageMismatch());
}

REX_TEST_CASE_METHOD(DigestTitle,
                     "Load refuses a DLL module whose digest differs from its library, before "
                     "the game loads it, and skips one not in the game files",
                     "[kernel]") {
  WriteImage(DigestFrom(0x01));
  WriteModule(folder.path / "game" / "a.xex", DigestFrom(0x77));
  auto image = rex::test::MakeTitleImage(nullptr, DigestFrom(0x01));
  image.register_modules = RegisterLibraryA;
  rex::kernel::RecompiledModule title_code("test_code", image);
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  const auto loaded = title.Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find("game:\\a.xex") != std::string::npos);
  CHECK(loaded.error().message.find(HexOf(kLibraryDigest)) != std::string::npos);
  const auto& mismatch = title.GetImageMismatch();
  REQUIRE(mismatch);
  CHECK(mismatch->path == "game:\\a.xex");
  CHECK(mismatch->patch_path == "game:\\a.xexp");
  CHECK_FALSE(mismatch->executable);
  CHECK_FALSE(mismatch->patch_present);
  CHECK(mismatch->file_digest == DigestFrom(0x77));
  CHECK(mismatch->code_digest == kLibraryDigest);
  CHECK_FALSE(title.IsLoaded());

  // A module that is not in the game files is left to the game.
  std::filesystem::remove(folder.path / "game" / "a.xex");
  const auto without = title.Load();
  INFO((without ? std::string() : without.error().message));
  REQUIRE(without);
  CHECK_FALSE(title.GetImageMismatch());
  title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
}

REX_TEST_CASE_METHOD(DigestTitle,
                     "A DLL module loads with its title update patch, and is refused without it",
                     "[kernel]") {
  WriteImage(DigestFrom(0x01));
  const auto module = folder.path / "game" / "a.xex";
  WriteModule(module, DigestFrom(0x05));
  auto image = rex::test::MakeTitleImage(nullptr, DigestFrom(0x01));
  image.register_modules = RegisterLibraryA;
  rex::kernel::RecompiledModule title_code("test_code", image);
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  REQUIRE_FALSE(title.Load());
  REQUIRE(title.GetImageMismatch());
  CHECK_FALSE(title.GetImageMismatch()->patch_present);
  CHECK(title.GetImageMismatch()->file_digest == DigestFrom(0x05));

  rex::test::WriteDigestPatch(module, kLibraryDigest);
  const auto loaded = title.Load();
  INFO((loaded ? std::string() : loaded.error().message));
  REQUIRE(loaded);
  CHECK_FALSE(title.GetImageMismatch());
  title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
}

REX_TEST_CASE_METHOD(DigestTitle,
                     "REX_GAME_FILES_CHECK=0 keeps no mismatch and checks no DLL module before "
                     "the launch",
                     "[kernel]") {
  WriteImage(DigestFrom(0x01));
  WriteModule(folder.path / "game" / "a.xex", DigestFrom(0x77));
  auto image = rex::test::MakeTitleImage(nullptr, DigestFrom(0x61));
  image.register_modules = RegisterLibraryA;
  rex::kernel::RecompiledModule title_code("test_code", image);
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  {
    // On: the executable is kept as the mismatch.
    rex::test::ScopedEnv on("REX_GAME_FILES_CHECK", "1");
    REQUIRE_FALSE(title.Load());
    CHECK(title.GetImageMismatch());
  }
  rex::test::ScopedEnv off("REX_GAME_FILES_CHECK", "0");
  // Off: Load still refuses the executable, as upstream does, but keeps nothing for the app.
  const auto loaded = title.Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find("does not match the recompiled code") != std::string::npos);
  CHECK_FALSE(title.GetImageMismatch());

  // A DLL module that differs is not checked before the launch: Load works.
  WriteImage(DigestFrom(0x61));
  const auto with_module = title.Load();
  INFO((with_module ? std::string() : with_module.error().message));
  REQUIRE(with_module);
  CHECK_FALSE(title.GetImageMismatch());
  title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
}

REX_TEST_CASE_METHOD(DigestTitle,
                     "Load says the digest cannot be read when the failed read has no message",
                     "[kernel]") {
  WriteImage(DigestFrom(0x01));
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(nullptr, DigestFrom(0x41)));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  auto* services = const_cast<rex::kernel::KernelServices*>(rex::kernel::GetKernelServices());
  REQUIRE(services != nullptr);
  rex::filesystem::IFileSystemFactory* real = services->file_system;
  SilentFailureFiles silent(*real);
  services->file_system = &silent;
  const auto loaded = title.Load();
  services->file_system = real;
  REQUIRE_FALSE(loaded);
  INFO(loaded.error().message);
  CHECK(loaded.error().message.find("cannot be read") != std::string::npos);
  CHECK(loaded.error().message.find("does not match") == std::string::npos);
  CHECK(title.GetImageMismatch().has_value());
}
