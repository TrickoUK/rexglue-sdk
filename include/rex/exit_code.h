/**
 * @file        exit_code.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/types.h>

namespace rex {

/**
 * Process exit codes of the SDK. An app uses 2 to 63 for codes of its own. 126 and above belong to
 * the shell and the operating system.
 */
enum class ExitCode : u8 {
  kSuccess = 0,   /**< The run did what was asked. */
  kFailure = 1,   /**< The run failed. */
  kUsage = 64,    /**< The command line is wrong. */
  /** The game files are not the release the recompiled code was built from, such as a game
   * without the title update the code needs. */
  kGameFilesMismatch = 65,
  kTempFail = 75, /**< Another instance holds the instance lock. Try again later. */
};

}  // namespace rex
