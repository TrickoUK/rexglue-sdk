/**
 * @file        filesystem/image_digest.h
 * @brief       What a read of an executable's section digest found, with the title update patch
 *              beside it, for the game files check
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>

#include <rex/result.h>
#include <rex/types.h>

namespace rex::filesystem {

/** The file that stopped a digest read. */
enum class ImageReadFailure : u8 {
  kNone,       /**< The digest was read. */
  kExecutable, /**< The executable (the base) cannot be opened or its header read. */
  kPatch,      /**< The title update patch beside it cannot be opened or its header read. */
  kApply,      /**< Both were read, but the patch's header delta cannot be applied. */
};

/** How the title update patch beside an executable names its base. */
enum class PatchBase : u8 {
  kNoPatch,    /**< No patch beside the executable, or it was not read. */
  kThisBase,   /**< Its delta descriptor names the signature of this executable. */
  kOtherBase,  /**< It names another signature: the patch was made for another release. */
  kNotAPatch,  /**< It is no delta patch, or has no delta descriptor. */
};

/**
 * The section digest of an executable, with its patch applied when one is beside it. The base the
 * patch names never decides whether the digest is read: the loader applies a patch made for
 * another base all the same (with a warning, as Xenia does), so only the digest decides a match.
 * It tells the game files check what to blame when the digest does not match.
 */
struct ImageDigestRead {
  std::array<u8, 0x14> digest{}; /**< Valid when failed is kNone. */
  /** The executable's own digest, without the patch. Valid when failed is not kExecutable. */
  std::array<u8, 0x14> base_digest{};
  ImageReadFailure failed = ImageReadFailure::kNone;
  PatchBase patch_base = PatchBase::kNoPatch;
  Error error; /**< Why the read stopped, when failed is not kNone. */

  [[nodiscard]] bool ok() const { return failed == ImageReadFailure::kNone; }
};

}  // namespace rex::filesystem
