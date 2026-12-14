/**
 * @file        tests/unit/kernel/title_image.h
 * @brief       A minimal title on disk and the recompiled image with its code and image ranges
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <cstddef>
#include <iterator>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include <rex/kernel/recompiled_module.h>
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/image.h>
#include <rex/filesystem/xex.h>

#include "base/xex_builder.h"
#include "filesystem/xex_image.h"
#include "rex_test.h"
#include "pe/pe_image.h"

namespace rex::test {

constexpr u32 kTitleImageBase = 0x82000000;
constexpr u32 kTitleEntry = 0x82001000;
constexpr u32 kTitleId = 0x4D5307E6;

inline std::vector<u8> BuildTitleImage() {
  std::vector<u8> image(0x2000, 0);
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image.data());
  dos->e_magic = IMAGE_DOS_SIGNATURE;
  dos->e_cblp = 0x90;
  dos->e_lfanew = 0x80;
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(image.data() + 0x80);
  nt->Signature = IMAGE_NT_SIGNATURE;
  nt->FileHeader.Machine = IMAGE_FILE_MACHINE_POWERPCBE;
  nt->FileHeader.NumberOfSections = 1;
  nt->FileHeader.SizeOfOptionalHeader = IMAGE_SIZEOF_NT_OPTIONAL_HEADER;
  nt->FileHeader.Characteristics = IMAGE_FILE_32BIT_MACHINE;
  nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
  nt->OptionalHeader.Subsystem = IMAGE_SUBSYSTEM_XBOX;
  nt->OptionalHeader.SizeOfHeaders = 0x1000;
  auto* section = reinterpret_cast<IMAGE_SECTION_HEADER*>(image.data() + 0x80 + 24 +
                                                          IMAGE_SIZEOF_NT_OPTIONAL_HEADER);
  std::memcpy(section->Name, ".text", 5);
  section->VirtualAddress = 0x1000;
  section->Misc.VirtualSize = 0x1000;
  section->Characteristics = rex::filesystem::kPESectionMemoryExecute;
  return image;
}

inline void WriteTitle(const std::filesystem::path& game_root,
                       const std::array<u8, 0x14>& section_digest = {}) {
  XEXSpec spec;
  spec.load_address = kTitleImageBase;
  spec.entry_point = kTitleEntry;
  spec.title_id = kTitleId;
  spec.image = BuildTitleImage();
  spec.section_digest = section_digest;
  const auto file = BuildXEX(spec);
  std::filesystem::create_directories(game_root);
  std::ofstream(game_root / "default.xex", std::ios::binary)
      .write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

inline ppc::PPCImage MakeTitleImage(const PPCFuncMapping* mappings = nullptr,
                                    const std::array<u8, 0x14>& section_digest = {}) {
  ppc::PPCImage image{};
  image.code_base = kTitleEntry;
  image.code_size = 0x1000;
  image.image_base = kTitleImageBase;
  image.image_size = 0x10000;
  image.func_mappings = mappings;
  image.section_digest = section_digest;
  return image;
}

/**
 * Sets the selector of a runtime to code.
 *
 * @param title The runtime.
 * @param code The module, which must outlive the runtime.
 */
inline void UseImage(kernel::TitleRuntime& title, kernel::RecompiledModule& code) {
  REQUIRE(title.SetImageSelector(
      [&code](const kernel::ImageQuery&) -> Result<kernel::IRecompiledImage*> {
        return static_cast<kernel::IRecompiledImage*>(&code);
      }));
}

/**
 * Writes a title update patch beside an executable on disk, the executable's name with p appended,
 * whose header delta gives the patched executable the section digest patched. Its image delta
 * changes two made-up bytes runs inside the first section, as BuildPatchBody does.
 *
 * @param executable The base executable, which must exist.
 * @param patched The section digest of the executable with the patch applied.
 * @param other_base True for a patch made for another release of the executable: its descriptor
 *                   names another signature hash.
 */
inline void WriteDigestPatch(const std::filesystem::path& executable,
                             const std::array<u8, 0x14>& patched, bool other_base = false) {
  std::vector<u8> base_file;
  {
    std::ifstream in(executable, std::ios::binary);
    base_file.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  auto base = filesystem::XEXImage::Parse(base_file);
  REQUIRE(base);
  const u32 security = (u32{base_file[0x10]} << 24) | (u32{base_file[0x11]} << 16) |
                       (u32{base_file[0x12]} << 8) | u32{base_file[0x13]};
  const u32 at =
      security + static_cast<u32>(offsetof(kernel::XEXSecurityInfoHeader, section_digest));
  // Header delta records (old, new, length, compressed): one stored LZX stream that writes the
  // new digest over the old one, then the end record.
  auto descriptor = BuildPatchDescriptor(*base);
  if (other_base) {
    descriptor[0xC] ^= 0xFF;  // The first byte of the source signature hash.
  }
  descriptor.resize(0x4C);
  const auto stream = LZXStoredStream(patched);
  const size_t record = descriptor.size();
  descriptor.resize(record + 12, 0);
  PutBE32(descriptor, record, at);
  PutBE32(descriptor, record + 4, at);
  PutBE16(descriptor, record + 8, static_cast<u16>(patched.size()));
  PutBE16(descriptor, record + 10, static_cast<u16>(stream.size()));
  descriptor.insert(descriptor.end(), stream.begin(), stream.end());
  descriptor.resize(descriptor.size() + 12, 0);
  PutBE32(descriptor, 0x0, static_cast<u32>(descriptor.size()));

  XEXSpec spec;
  spec.module_flags = kernel::kXEXModulePatchDelta;
  spec.compression = kernel::kXEXCompressionDelta;
  spec.patch_descriptor = descriptor;
  spec.patch_body = BuildPatchBody(0x1100, 0x1010);
  const auto file = BuildXEX(spec);
  std::filesystem::path patch = executable;
  patch += "p";
  std::ofstream(patch, std::ios::binary)
      .write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

/**
 * Writes a file beside an executable, named as its title update patch, that is a delta patch with
 * no delta descriptor: it cannot be applied.
 */
inline void WriteDescriptorlessPatch(const std::filesystem::path& executable) {
  XEXSpec spec;
  spec.module_flags = kernel::kXEXModulePatchDelta;
  spec.image = std::vector<u8>(0x100, 0);
  const auto file = BuildXEX(spec);
  std::filesystem::path patch = executable;
  patch += "p";
  std::ofstream(patch, std::ios::binary)
      .write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

/** Holds a module over an image, as a base class that builds before the app that takes it. */
class CodeHolder {
 public:
  explicit CodeHolder(const ppc::PPCImage& image) : code_("test_code", image) {}

  kernel::RecompiledModule& GetCode() { return code_; }

 private:
  kernel::RecompiledModule code_;
};

}  // namespace rex::test
