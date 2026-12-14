/**
 * @file        install/zip_reader.cpp
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "install/zip_reader.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>

#include <zlib.h>

namespace rex::install {

namespace {

constexpr size_t kChunk = size_t{1} << 20;
/** The end record and the longest comment behind it. */
constexpr u64 kEndSearch = 22 + 0xFFFF;
constexpr u64 kMaxDirectory = u64{64} << 20;

u16 Le16(const u8* p) {
  return static_cast<u16>(p[0] | (p[1] << 8));
}
u32 Le32(const u8* p) {
  return static_cast<u32>(Le16(p)) | (static_cast<u32>(Le16(p + 2)) << 16);
}
u64 Le64(const u8* p) {
  return static_cast<u64>(Le32(p)) | (static_cast<u64>(Le32(p + 4)) << 32);
}

std::unexpected<Error> Bad(const std::filesystem::path& zip, std::string_view why) {
  return std::unexpected(Error(ErrorCategory::kIO, std::format("'{}': {}", zip.string(), why)));
}

bool ReadExact(std::ifstream& stream, u64 offset, std::span<u8> out) {
  stream.clear();
  stream.seekg(static_cast<std::streamoff>(offset));
  stream.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
  return stream.gcount() == static_cast<std::streamsize>(out.size());
}

/** Replaces the 32-bit fields that overflowed with the values of the zip64 extra field. */
void ApplyZip64(std::span<const u8> extra, ZipEntry& entry) {
  for (size_t at = 0; at + 4 <= extra.size();) {
    const u16 id = Le16(&extra[at]);
    const size_t length = Le16(&extra[at + 2]);
    at += 4;
    if (at + length > extra.size()) {
      return;
    }
    if (id == 1) {
      size_t field = at;
      auto take = [&](u64& value) {
        if (value == 0xFFFFFFFFu && field + 8 <= at + length) {
          value = Le64(&extra[field]);
          field += 8;
        }
      };
      take(entry.size);
      take(entry.compressed_size);
      take(entry.header_offset);
    }
    at += length;
  }
}

}  // namespace

Result<std::vector<ZipEntry>> ListZip(const std::filesystem::path& zip) {
  std::ifstream stream(zip, std::ios::binary | std::ios::ate);
  if (!stream) {
    return Bad(zip, "cannot open");
  }
  const u64 length = static_cast<u64>(stream.tellg());
  if (length < 22) {
    return Bad(zip, "not a zip file");
  }
  std::vector<u8> tail(static_cast<size_t>(std::min(length, kEndSearch)));
  if (!ReadExact(stream, length - tail.size(), tail)) {
    return Bad(zip, "cannot read");
  }
  size_t end = tail.size() - 22;
  while (Le32(&tail[end]) != 0x06054B50) {
    if (end == 0) {
      return Bad(zip, "not a zip file, or cut short");
    }
    --end;
  }
  u64 count = Le16(&tail[end + 10]);
  u64 directory_size = Le32(&tail[end + 12]);
  u64 directory_offset = Le32(&tail[end + 16]);
  const u64 end_offset = length - tail.size() + end;
  if (end_offset >= 20) {
    u8 locator[20];
    if (ReadExact(stream, end_offset - 20, locator) && Le32(locator) == 0x07064B50) {
      u8 record[56];
      if (!ReadExact(stream, Le64(&locator[8]), record) || Le32(record) != 0x06064B50) {
        return Bad(zip, "damaged zip64 end record");
      }
      count = Le64(&record[32]);
      directory_size = Le64(&record[40]);
      directory_offset = Le64(&record[48]);
    }
  }
  if (directory_size > kMaxDirectory || directory_offset > length ||
      directory_size > length - directory_offset) {
    return Bad(zip, "damaged directory");
  }
  std::vector<u8> directory(static_cast<size_t>(directory_size));
  if (!ReadExact(stream, directory_offset, directory)) {
    return Bad(zip, "cannot read the directory");
  }
  std::vector<ZipEntry> entries;
  size_t at = 0;
  for (u64 index = 0; index < count; ++index) {
    if (at + 46 > directory.size() || Le32(&directory[at]) != 0x02014B50) {
      return Bad(zip, "damaged directory entry");
    }
    const u8* record = &directory[at];
    const size_t name_length = Le16(record + 28);
    const size_t extra_length = Le16(record + 30);
    const size_t comment_length = Le16(record + 32);
    if (at + 46 + name_length + extra_length + comment_length > directory.size()) {
      return Bad(zip, "damaged directory entry");
    }
    ZipEntry entry;
    entry.encrypted = (Le16(record + 8) & 1) != 0;
    entry.method = Le16(record + 10);
    entry.crc32 = Le32(record + 16);
    entry.compressed_size = Le32(record + 20);
    entry.size = Le32(record + 24);
    entry.header_offset = Le32(record + 42);
    entry.name.assign(reinterpret_cast<const char*>(record + 46), name_length);
    ApplyZip64(std::span(record + 46 + name_length, extra_length), entry);
    at += 46 + name_length + extra_length + comment_length;
    std::ranges::replace(entry.name, '\\', '/');
    if (!entry.name.empty() && entry.name.back() != '/') {
      entries.push_back(std::move(entry));
    }
  }
  return entries;
}

Result<void> ReadZipEntry(const std::filesystem::path& zip, const ZipEntry& entry,
                          const ZipSink& sink) {
  if (entry.encrypted) {
    return Bad(zip, std::format("'{}' is password protected", entry.name));
  }
  if (entry.method != 0 && entry.method != 8) {
    return Bad(zip, std::format("'{}' uses a compression method that is not supported", entry.name));
  }
  std::ifstream stream(zip, std::ios::binary);
  u8 local[30];
  if (!stream || !ReadExact(stream, entry.header_offset, local) || Le32(local) != 0x04034B50) {
    return Bad(zip, std::format("'{}' has a damaged header", entry.name));
  }
  stream.seekg(static_cast<std::streamoff>(entry.header_offset + 30 + Le16(local + 26) +
                                           Le16(local + 28)));
  z_stream inflater{};
  if (entry.method == 8 && inflateInit2(&inflater, -MAX_WBITS) != Z_OK) {
    return Bad(zip, "cannot start the decompressor");
  }
  struct End {
    z_stream* stream;
    ~End() {
      if (stream) {
        inflateEnd(stream);
      }
    }
  } end{entry.method == 8 ? &inflater : nullptr};

  std::vector<u8> in(kChunk);
  std::vector<u8> out(kChunk);
  u64 left = entry.compressed_size;
  u64 produced = 0;
  uLong crc = crc32(0, nullptr, 0);
  bool finished = false;
  while (!finished) {
    const size_t wanted = static_cast<size_t>(std::min<u64>(left, in.size()));
    stream.read(reinterpret_cast<char*>(in.data()), static_cast<std::streamsize>(wanted));
    if (stream.gcount() != static_cast<std::streamsize>(wanted)) {
      return Bad(zip, std::format("'{}' is cut short", entry.name));
    }
    left -= wanted;
    inflater.next_in = in.data();
    inflater.avail_in = static_cast<uInt>(wanted);
    do {
      std::span<const u8> piece;
      int status = Z_OK;
      if (entry.method == 0) {
        piece = std::span(in.data(), wanted);
        finished = left == 0;
        inflater.avail_in = 0;
      } else {
        inflater.next_out = out.data();
        inflater.avail_out = static_cast<uInt>(out.size());
        status = inflate(&inflater, Z_NO_FLUSH);
        if (status != Z_OK && status != Z_STREAM_END && status != Z_BUF_ERROR) {
          return Bad(zip, std::format("'{}' is damaged", entry.name));
        }
        piece = std::span(out.data(), out.size() - inflater.avail_out);
        finished = status == Z_STREAM_END;
      }
      produced += piece.size();
      if (produced > entry.size) {
        return Bad(zip, std::format("'{}' is longer than the directory says", entry.name));
      }
      crc = crc32(crc, piece.data(), static_cast<uInt>(piece.size()));
      if (!piece.empty() && !sink(piece)) {
        return Ok();
      }
    } while (!finished && entry.method == 8 && (inflater.avail_in != 0 || inflater.avail_out == 0));
    if (!finished && left == 0) {
      return Bad(zip, std::format("'{}' is cut short", entry.name));
    }
  }
  if (produced != entry.size || crc != entry.crc32) {
    return Bad(zip, std::format("'{}' is damaged (length or CRC)", entry.name));
  }
  return Ok();
}

}  // namespace rex::install
