/**
 * @file        tests/title_update_patch.h
 * @brief       A made-up title update patch header
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <vector>

#include <rex/types.h>

#include "unit/base/xex_builder.h"

namespace rex::test {

/** Where the delta descriptor of MakeTitleUpdatePatch stands. */
inline constexpr u32 kPatchDescriptor = 0x40;

/** A patch header with only what the number is read from: one optional header, the delta
 * descriptor, with a target version of 0.0.number.qfe. */
inline std::vector<u8> MakeTitleUpdatePatch(u32 number, u32 qfe = 7) {
  std::vector<u8> bytes(0x100, 0);
  PutBE32(bytes, 0x00, 0x58455832);  // 'XEX2'
  PutBE32(bytes, 0x08, 0x100);       // header size
  PutBE32(bytes, 0x14, 1);           // header count
  PutBE32(bytes, 0x18, 0x000005FF);  // the delta patch descriptor
  PutBE32(bytes, 0x1C, kPatchDescriptor);
  PutBE32(bytes, kPatchDescriptor, 0x5C);  // its size
  PutBE32(bytes, kPatchDescriptor + 4, (number << 8) | qfe);
  return bytes;
}

/** Writes bytes as a file, making its folder. */
inline void WritePatchFile(const std::filesystem::path& file, const std::vector<u8>& bytes) {
  std::filesystem::create_directories(file.parent_path());
  std::ofstream(file, std::ios::binary)
      .write(reinterpret_cast<const char*>(bytes.data()),
             static_cast<std::streamsize>(bytes.size()));
}

}  // namespace rex::test
