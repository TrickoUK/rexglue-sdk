/**
 * @file        filesystem/full_transfer.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cerrno>
#include <cstddef>
#include <optional>

#include <sys/types.h>

namespace rex::filesystem {

/**
 * Repeats a host read or write until it has moved every byte. The host may move fewer than asked,
 * on a full disk, a network share or a FUSE mount, and report success.
 *
 * @tparam Transfer Takes the bytes done and the bytes left, returns what pread and pwrite return.
 * @param size The bytes to move.
 * @param transfer The host call.
 * @return The bytes moved, fewer than size only where a call moved none (the end of the file).
 *         Empty when a call failed, with the cause in errno.
 */
template <typename Transfer>
std::optional<size_t> TransferAll(size_t size, Transfer transfer) {
  size_t done = 0;
  do {
    const ssize_t count = transfer(done, size - done);
    if (count < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::nullopt;
    }
    if (count == 0) {
      break;
    }
    done += static_cast<size_t>(count);
  } while (done < size);
  return done;
}

/**
 * TransferAll for a write, which has no end of the file to stop at: a call that moves nothing is a
 * failure too, with ENOSPC in errno.
 *
 * @return True when every byte is written.
 */
template <typename Transfer>
bool WriteAll(size_t size, Transfer transfer) {
  const std::optional<size_t> moved = TransferAll(size, transfer);
  if (moved && *moved < size) {
    errno = ENOSPC;
  }
  return moved == size;
}

}  // namespace rex::filesystem
