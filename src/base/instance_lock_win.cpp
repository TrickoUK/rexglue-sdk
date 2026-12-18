/**
 * @file        base/instance_lock_win.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/platform/process.h>

#include <format>
#include <string>

#include <windows.h>

#include <rex/string/text.h>

namespace rex::platform {

struct detail::LockHandle {
  HANDLE mutex = nullptr;
  HANDLE file = INVALID_HANDLE_VALUE;
  ~LockHandle() {
    if (mutex) {
      ReleaseMutex(mutex);
      CloseHandle(mutex);
    }
    if (file != INVALID_HANDLE_VALUE) {
      OVERLAPPED overlapped{};
      UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &overlapped);
      CloseHandle(file);
    }
  }
};

Result<InstanceLock> InstanceLock::Acquire(std::string_view name) {
  const std::u16string wide = rex::string::ToUTF16(std::format("Local\\rex-{}", name));
  HANDLE mutex = CreateMutexW(nullptr, TRUE, reinterpret_cast<LPCWSTR>(wide.c_str()));
  if (!mutex) {
    return Err<InstanceLock>(ErrorCategory::kPlatform,
                             std::format("CreateMutexW failed ({})", GetLastError()));
  }
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(mutex);
    return Err<InstanceLock>(ErrorCategory::kPlatform,
                             std::format("another instance holds '{}'", name),
                             ERROR_ALREADY_EXISTS);
  }
  auto handle = std::make_unique<detail::LockHandle>();
  handle->mutex = mutex;
  return InstanceLock(std::move(handle));
}

Result<InstanceLock> InstanceLock::AcquireFile(const std::filesystem::path& path) {
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    return Err<InstanceLock>(
        ErrorCategory::kPlatform,
        std::format("cannot open '{}' ({})", rex::string::PathToUTF8(path), error),
        error == ERROR_LOCK_VIOLATION ? static_cast<int>(ERROR_ACCESS_DENIED)
                                      : static_cast<int>(error));
  }
  OVERLAPPED overlapped{};
  if (!LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD,
                  &overlapped)) {
    const DWORD error = GetLastError();
    CloseHandle(file);
    if (error == ERROR_LOCK_VIOLATION) {
      return Err<InstanceLock>(
          ErrorCategory::kPlatform,
          std::format("another holder has '{}'", rex::string::PathToUTF8(path)),
          static_cast<int>(ERROR_LOCK_VIOLATION));
    }
    return Err<InstanceLock>(
        ErrorCategory::kPlatform,
        std::format("cannot lock '{}' ({})", rex::string::PathToUTF8(path), error),
        static_cast<int>(error));
  }
  auto handle = std::make_unique<detail::LockHandle>();
  handle->file = file;
  return InstanceLock(std::move(handle));
}

bool InstanceLock::IsHeldElsewhere(const Error& error) {
  return error.category == ErrorCategory::kPlatform &&
         error.code == static_cast<int>(ERROR_LOCK_VIOLATION);
}

InstanceLock::InstanceLock(std::unique_ptr<detail::LockHandle> handle)
    : handle_(std::move(handle)) {}
InstanceLock::InstanceLock(InstanceLock&&) noexcept = default;
InstanceLock& InstanceLock::operator=(InstanceLock&&) noexcept = default;
InstanceLock::~InstanceLock() = default;

}  // namespace rex::platform
