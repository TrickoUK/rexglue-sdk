#pragma once

#include <array>
#include <cstdlib>
#include <format>
#include <functional>
#include <memory>
#include <span>
#include <vector>
#include <string_view>

#include <rex/filesystem/file_system.h>
#include <rex/filesystem/file_system_factory.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/memory/host.h>
#include <rex/module.h>
#include <rex/string/path.h>

#include "filesystem/container.h"
#include "filesystem/file_system.h"
#include "filesystem/xdbf_title_data.h"
#include "filesystem/xex_image.h"
#include <rex/kernel/types/xex.h>

REXLOG_TABLE(kFileSystemLog, filesystem)

namespace rex::filesystem {

class FileSystemModule final : public Module, public IFileSystemFactory {
 public:
  REX_MODULE_NAME("rexfilesystem")
  REX_SERVES(::rex::filesystem::IFileSystemFactory)
  REX_NEEDS(ILogger)

  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override {
    memory::SetTagName(kFilesystem, "Filesystem");
    logger_ = factory.Get<ILogger>();
    return logger_->AddCategories(log::kFileSystemLog);
  }

  void Disconnect() override {
    logger_->RemoveCategories(log::kFileSystemLog);
    logger_ = nullptr;
  }

  std::unique_ptr<IFileSystem> Create() override { return std::make_unique<FileSystem>(); }

  Result<std::unique_ptr<IXEXImage>> ParseXEX(std::span<const u8> file) override {
    auto image = XEXImage::Parse(file);
    if (!image) {
      return Err<std::unique_ptr<IXEXImage>>(image.error());
    }
    return std::unique_ptr<IXEXImage>(std::make_unique<XEXImage>(std::move(*image)));
  }

  Result<std::unique_ptr<IContainerImage>> OpenContainer(
      const std::filesystem::path& path) override {
    auto container = Container::Open(path);
    if (!container) {
      return Err<std::unique_ptr<IContainerImage>>(container.error());
    }
    return std::unique_ptr<IContainerImage>(std::make_unique<Container>(std::move(*container)));
  }

  std::unique_ptr<IXDBFTitleData> OpenXDBF(const u8* data, size_t data_size) override {
    return std::make_unique<XDBFTitleData>(data, data_size);
  }

  Result<PEInfo> ParsePE(std::span<const u8> image) override { return filesystem::ParsePE(image); }

  std::optional<XEXOptHeaderEntry> FindXEXOptHeader(std::span<const u8> header,
                                                    kernel::XEXHeaderKey key) override {
    return FindOptHeaderEntry(header, key);
  }

  Result<XContentPackageHeader> ReadPackageHeader(std::span<const u8> bytes) override {
    return ReadSTFSHeader(bytes);
  }

  Result<XContentPackageHeader> ReadPackageHeader(const std::filesystem::path& path) override {
    return ReadSTFSHeader(path);
  }

  Result<std::array<u8, 0x14>> ReadImageDigest(IFileSystemProvider& source,
                                               std::string_view entry) override {
    auto open = [&source](std::string_view path) -> Result<HeaderSource> {
      auto reader = source.Open(path);
      if (!reader) {
        return Err<HeaderSource>(reader.error());
      }
      std::shared_ptr<IFileReader> file = std::move(*reader);
      return HeaderSource{file->GetSize(), [file](std::span<u8> buffer, u64 offset) {
                            return file->Read(buffer, offset);
                          }};
    };
    const std::string patch_path = std::string(entry) + "p";
    return AsResult(ReadDigest(
        open, entry, source.Stat(patch_path) ? std::string_view(patch_path) : std::string_view()));
  }

  Result<std::array<u8, 0x14>> ReadImageDigest(IFileSystem& files, std::string_view path) override {
    return AsResult(InspectImageDigest(files, path));
  }

  ImageDigestRead InspectImageDigest(IFileSystem& files, std::string_view path) override {
    auto open = [&files](std::string_view file_path) -> Result<HeaderSource> {
      auto opened = files.Open(file_path, OpenOptions{});
      if (!opened) {
        return Err<HeaderSource>(opened.error());
      }
      std::shared_ptr<IFile> file = std::move(opened->file);
      return HeaderSource{file->GetInfo().size, [file](std::span<u8> buffer, u64 offset) {
                            return file->Read(buffer, offset);
                          }};
    };
    const std::string patch_path = std::string(path) + "p";
    return ReadDigest(open, path,
                      files.Stat(patch_path) ? std::string_view(patch_path) : std::string_view());
  }

 private:
  struct HeaderSource {
    u64 size = 0;
    std::function<Result<size_t>(std::span<u8> buffer, u64 offset)> read;
  };

  static Result<XEXImage> ReadHeaders(const HeaderSource& source) {
    constexpr size_t kPrefixSize = 0x18;
    alignas(4) std::array<u8, kPrefixSize> prefix{};
    auto got = source.read(prefix, 0);
    if (!got) {
      return Err<XEXImage>(got.error());
    }
    if (*got < prefix.size()) {
      return Err<XEXImage>(
          BuildError(FileSystemError::kCorrupt, "the executable is shorter than an XEX header"));
    }
    const u32 header_size = reinterpret_cast<const kernel::XEXHeader*>(prefix.data())->header_size;
    if (header_size < kPrefixSize || header_size > source.size) {
      return Err<XEXImage>(
          BuildError(FileSystemError::kCorrupt, "the XEX header size is out of range"));
    }
    std::vector<u8> header(header_size);
    got = source.read(header, 0);
    if (!got) {
      return Err<XEXImage>(got.error());
    }
    if (*got < header.size()) {
      return Err<XEXImage>(
          BuildError(FileSystemError::kCorrupt, "the executable is shorter than its XEX header"));
    }
    return XEXImage::Parse(header);
  }

  /** REX_PATCH_BASE_CHECK=0: the patch's base is not compared. Read at each read (a few a launch). */
  static bool CheckPatchBase() {
    const char* value = std::getenv("REX_PATCH_BASE_CHECK");
    return !(value && value[0] == '0');
  }

  static Result<std::array<u8, 0x14>> AsResult(ImageDigestRead read) {
    if (!read.ok()) {
      return Err<std::array<u8, 0x14>>(std::move(read.error));
    }
    return read.digest;
  }

  /** The base a patch names, compared with the executable's signature. */
  static PatchBase PatchBaseOf(const XEXImage& image, const XEXImage& patch) {
    if (!patch.HasDeltaDescriptor()) {
      return PatchBase::kNotAPatch;
    }
    if (!CheckPatchBase()) {
      return PatchBase::kNotChecked;
    }
    return image.IsPatchFor(patch) ? PatchBase::kThisBase : PatchBase::kOtherBase;
  }

  template <typename Open>
  static ImageDigestRead ReadDigest(Open& open, std::string_view path,
                                    std::string_view patch_path) {
    ImageDigestRead read;
    const auto fail = [&read](ImageReadFailure failed, Error error) {
      read.failed = failed;
      read.error = std::move(error);
      return read;
    };
    auto source = open(path);
    if (!source) {
      return fail(ImageReadFailure::kExecutable, source.error());
    }
    auto image = ReadHeaders(*source);
    if (!image) {
      return fail(ImageReadFailure::kExecutable, image.error());
    }
    if (patch_path.empty()) {
      read.digest = image->GetSecurity().section_digest;
      return read;
    }
    auto patch_source = open(patch_path);
    if (!patch_source) {
      return fail(ImageReadFailure::kPatch, patch_source.error());
    }
    auto patch = ReadHeaders(*patch_source);
    if (!patch) {
      return fail(ImageReadFailure::kPatch, patch.error());
    }
    // The base the patch names only tells what to blame when the digest does not match: the
    // loader applies a patch made for another base all the same (with a warning, as Xenia does),
    // so a re-signed base with the same code still loads. REX_PATCH_BASE_CHECK=0 skips it.
    read.patch_base = PatchBaseOf(*image, *patch);
    auto patched = image->ApplyHeaderDelta(*patch);
    if (!patched) {
      return fail(ImageReadFailure::kApply, patched.error());
    }
    read.digest = (*patched)->GetSecurity().section_digest;
    return read;
  }

  ILogger* logger_ = nullptr;
};

}  // namespace rex::filesystem
