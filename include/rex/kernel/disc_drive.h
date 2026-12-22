/**
 * @file        kernel/disc_drive.h
 * @brief       The disc drive of a multi disc title
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <functional>

#include <rex/result.h>
#include <rex/types.h>

namespace rex::kernel {

/**
 * The disc in the drive of the loaded title, which game: reads. It starts as the disc of the
 * executable, or the disc title.disc names, and InsertDisc changes it while the title runs.
 */
class IDiscDrive {
 public:
  virtual ~IDiscDrive() = default;

  /** Returns the number of the disc in the drive, from 1. */
  [[nodiscard]] virtual u32 GetInsertedDisc() const = 0;

  /**
   * Mounts another disc of the title as game:. The disc comes from the title.disc<n>_root setting,
   * or is the game source the title was loaded from for the disc of the executable. A disc is
   * taken only when its executable has the title ID and disc count of the running one and the disc
   * number asked for. Open files keep reading the disc they were opened on. Each disc keeps its
   * own writes until Unload.
   *
   * @param commit Called once, when nothing can fail any more and just before the disc changes,
   *        also when the disc is already in. A false return leaves the drive unchanged, such as for
   *        a request cancelled while the disc was read. It must not call the file system or this
   *        drive. Empty commits.
   * @return Ok, or an error that names what stopped it. The disc in the drive is unchanged then.
   */
  [[nodiscard]] virtual Result<void> InsertDisc(u32 disc_number,
                                                const std::function<bool()>& commit) = 0;
};

}  // namespace rex::kernel
