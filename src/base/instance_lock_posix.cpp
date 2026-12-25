/**
 * @file        base/instance_lock_posix.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/platform.h>
#include <rex/platform/process.h>
#include <rex/string/text.h>

#include <cerrno>
#include <format>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace rex::platform {

struct detail::LockHandle {
  i32 fd = -1;
  ~LockHandle() {
    if (fd >= 0) {
      flock(fd, LOCK_UN);
      close(fd);
    }
  }
};

Result<InstanceLock> InstanceLock::Acquire(std::string_view name) {
  std::string runtime_dir = GetEnvironmentValue("XDG_RUNTIME_DIR").value_or("");
#if REX_PLATFORM_ANDROID
  // Android has no /tmp. adb shell sets TMPDIR.
  if (runtime_dir.empty()) {
    runtime_dir = GetEnvironmentValue("TMPDIR").value_or("/data/local/tmp");
  }
#endif
  const std::string_view directory = runtime_dir.empty() ? std::string_view("/tmp") : runtime_dir;
  const std::string path = std::format("{}/rex-{}.lock", directory, name);
  const i32 fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) {
    return Err<InstanceLock>(ErrorCategory::kPlatform, std::format("cannot open {}", path));
  }
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    close(fd);
    return Err<InstanceLock>(ErrorCategory::kPlatform,
                             std::format("another instance holds '{}'", name), EWOULDBLOCK);
  }
  auto handle = std::make_unique<detail::LockHandle>();
  handle->fd = fd;
  return InstanceLock(std::move(handle));
}

Result<InstanceLock> InstanceLock::AcquireFile(const std::filesystem::path& path) {
  const i32 fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) {
    const int error = errno;
    return Err<InstanceLock>(ErrorCategory::kPlatform,
                             std::format("cannot open {}, {}", rex::string::PathToUTF8(path),
                                         std::generic_category().message(error)),
                             error == EWOULDBLOCK ? EIO : error);
  }
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const int error = errno;
    close(fd);
    if (error == EWOULDBLOCK) {
      return Err<InstanceLock>(
          ErrorCategory::kPlatform,
          std::format("another holder has '{}'", rex::string::PathToUTF8(path)), EWOULDBLOCK);
    }
    return Err<InstanceLock>(ErrorCategory::kPlatform,
                             std::format("cannot lock '{}', {}", rex::string::PathToUTF8(path),
                                         std::generic_category().message(error)),
                             error);
  }
  auto handle = std::make_unique<detail::LockHandle>();
  handle->fd = fd;
  return InstanceLock(std::move(handle));
}

bool InstanceLock::IsHeldElsewhere(const Error& error) {
  return error.category == ErrorCategory::kPlatform && error.code == EWOULDBLOCK;
}

InstanceLock::InstanceLock(std::unique_ptr<detail::LockHandle> handle)
    : handle_(std::move(handle)) {}
InstanceLock::InstanceLock(InstanceLock&&) noexcept = default;
InstanceLock& InstanceLock::operator=(InstanceLock&&) noexcept = default;
InstanceLock::~InstanceLock() = default;

}  // namespace rex::platform
