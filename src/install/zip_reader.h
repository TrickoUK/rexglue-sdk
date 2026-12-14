/**
 * @file        install/zip_reader.h
 * @brief       Reads stored and deflated entries of a zip file, zip64 included.
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include <rex/result.h>
#include <rex/types.h>

namespace rex::install {

struct ZipEntry {
  std::string name;
  u64 size = 0;
  u64 compressed_size = 0;
  u64 header_offset = 0;
  u32 crc32 = 0;
  u16 method = 0;  ///< 0 stored, 8 deflate.
  bool encrypted = false;
};

/** The entries of a zip file, folders left out. */
[[nodiscard]] Result<std::vector<ZipEntry>> ListZip(const std::filesystem::path& zip);

/** Returns false to stop the read. */
using ZipSink = std::function<bool(std::span<const u8>)>;

/**
 * Streams an entry's contents to sink. The length and CRC are checked when the whole entry is read;
 * a sink that stops early is not an error.
 */
[[nodiscard]] Result<void> ReadZipEntry(const std::filesystem::path& zip, const ZipEntry& entry,
                                        const ZipSink& sink);

}  // namespace rex::install
