/**
 * @file        tests/unit/kernel/disc_image.h
 * @brief       Made-up discs of a multi disc title
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <rex/kernel/types/xex.h>
#include <rex/types.h>

#include "base/xex_builder.h"
#include "kernel/title_image.h"

namespace rex::test {

/** The executable of disc `disc` of `count`, with the multi disc swap privilege. */
inline std::vector<u8> BuildDiscXEX(u8 disc, u8 count, u32 title_id = kTitleId) {
  XEXSpec spec;
  spec.load_address = kTitleImageBase;
  spec.entry_point = kTitleEntry;
  spec.title_id = title_id;
  spec.image = BuildTitleImage();
  spec.disc_number = disc;
  spec.disc_count = count;
  spec.system_flags = kernel::kXEXSystemMultiDiscSwap;
  return BuildXEX(spec);
}

inline void WriteFile(const std::filesystem::path& path, std::string_view text) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary).write(text.data(),
                                              static_cast<std::streamsize>(text.size()));
}

/** Writes a disc folder: the executable and data.txt, which holds `data`. */
inline void WriteDisc(const std::filesystem::path& root, u8 disc, u8 count, std::string_view data,
                      u32 title_id = kTitleId) {
  const std::vector<u8> xex = BuildDiscXEX(disc, count, title_id);
  WriteFile(root / "default.xex",
            std::string_view(reinterpret_cast<const char*>(xex.data()), xex.size()));
  WriteFile(root / "data.txt", data);
}

}  // namespace rex::test
