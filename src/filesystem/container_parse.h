/**
 * @file        filesystem/container_parse.h
 * @brief       Container parsers behind Container::Open
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <rex/filesystem/stfs.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/result.h>
#include <rex/types.h>

namespace rex::filesystem::detail {

/**
 * Copies a value out of a byte span.
 *
 * @param offset Byte offset of the value.
 * @return The value, or empty when it does not fit inside bytes.
 */
template <typename T>
std::optional<T> ReadAt(std::span<const u8> bytes, u64 offset) {
  if (offset > bytes.size() || bytes.size() - offset < sizeof(T)) {
    return std::nullopt;
  }
  T value;
  std::memcpy(&value, bytes.data() + offset, sizeof(T));
  return value;
}

inline bool IsInBounds(std::span<const u8> bytes, u64 offset, u64 length) {
  return offset <= bytes.size() && bytes.size() - offset >= length;
}

inline rex::Error Corrupt(std::string message) {
  return BuildError(FileSystemError::kCorrupt, std::move(message));
}

/**
 * What a directory table entry of a GDFX or SVOD folder (XDVDFS layout) holds.
 *
 * An entry is 14 header bytes (left and right ordinals, data block, length, attributes, name
 * length) followed by the name. Two kinds of bytes look like entries without being files:
 * - kPadding: 0xFF fill, which pads the table sectors. Both ordinals are 0xFFFF and the data
 *   block is 0xFFFFFFFF, so the bytes name no file and link to nothing.
 * - kNameless: a name length of 0. No host or guest path can name such an entry. An empty
 *   folder whose table sector is zero filled reads as one of these at ordinal 0, with no links,
 *   no data and no attributes. Xenia lists it as a file with an empty name; the parsers leave it
 *   out of the tree (with a warning) and still follow its links.
 */
enum class TableEntryKind : u8 { kEntry, kNameless, kPadding };

inline TableEntryKind ClassifyTableEntry(u16 node_l, u16 node_r, u32 data_block, u8 name_length) {
  if (node_l == 0xFFFF && node_r == 0xFFFF && data_block == 0xFFFFFFFF) {
    return TableEntryKind::kPadding;
  }
  return name_length == 0 ? TableEntryKind::kNameless : TableEntryKind::kEntry;
}

/** Joins the names from the root to a node with backslashes, for messages. */
inline std::string NodePathForLog(const std::vector<ContainerNode>& nodes, u32 index) {
  std::string path;
  while (index != 0 && index < nodes.size()) {
    path = nodes[index].info.name + (path.empty() ? "" : "\\") + path;
    index = nodes[index].parent;
  }
  return path;
}

/**
 * Parses an STFS package into nodes. nodes holds the root on entry.
 *
 * @param header The package header.
 * @param file The whole package file.
 * @param nodes The node list to fill.
 * @return kCorrupt when a table, a chain or an index is out of range.
 */
[[nodiscard]] Result<void> ParseSTFS(const XContentPackageHeader& header, std::span<const u8> file,
                                     std::vector<ContainerNode>& nodes);

/**
 * Parses an SVOD package into nodes. nodes holds the root on entry.
 *
 * @param header The package header.
 * @param files Data files. A single file package has only the header file.
 * @param nodes The node list to fill.
 * @return kCorrupt when the magic block is missing or an entry is out of range.
 */
[[nodiscard]] Result<void> ParseSVOD(const XContentPackageHeader& header,
                                     std::span<const std::span<const u8>> files,
                                     std::vector<ContainerNode>& nodes);

/** Reports whether an image holds the GDFX magic at one of the candidate offsets. */
bool IsGDFX(std::span<const u8> image);

/**
 * Parses a GDFX disc image into nodes. nodes holds the root on entry.
 *
 * @param nodes The node list to fill.
 * @return kCorrupt when the magic is missing or an entry is out of range.
 */
[[nodiscard]] Result<void> ParseGDFX(std::span<const u8> image, std::vector<ContainerNode>& nodes);

}  // namespace rex::filesystem::detail
