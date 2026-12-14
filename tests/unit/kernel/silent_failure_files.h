/**
 * @file        tests/unit/kernel/silent_failure_files.h
 * @brief       A made-up file system factory whose digest read fails without a message
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

#include <rex/filesystem/file_system_factory.h>

namespace rex::test {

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

}  // namespace rex::test
