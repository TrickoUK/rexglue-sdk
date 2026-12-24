#include "filesystem/host_file.h"
#include "base/env_switch.h"
#include "filesystem/full_transfer.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <format>
#include <optional>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/sysmacros.h>
#endif
#include <unistd.h>

#include <rex/chrono.h>
#include <rex/platform.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_open.h>
#include <rex/string/text.h>

namespace rex::filesystem {

namespace {

u64 ToFileTime(time_t seconds) {
  return WinSystemClock::ToFileTime(
      WinSystemClock::from_sys(std::chrono::sys_seconds{std::chrono::seconds{seconds}}));
}

/** What the host says of a file, and the time it was created. */
struct HostStatus {
  struct stat st{};
  time_t created = 0;
};

/**
 * Reads what the host says of a file. The creation time is the time of its last status change where
 * the file system keeps none, which a write, a rename or a new mode moves. It is always that with
 * REX_FILE_BIRTH_TIME=0 (kill switch).
 *
 * @return Empty when the host has no such file.
 */
std::optional<HostStatus> ReadStat(const std::filesystem::path& path) {
  static const bool kReadsBirthTime = ReadEnvSwitch("REX_FILE_BIRTH_TIME");
  HostStatus result;
#if defined(__linux__) && defined(STATX_BTIME)
  struct statx extended{};
  const bool read = kReadsBirthTime && statx(AT_FDCWD, path.c_str(), 0,
                                             STATX_BASIC_STATS | STATX_BTIME, &extended) == 0;
  // A sandbox can refuse the call itself with EPERM.
  if (kReadsBirthTime && !read && errno != ENOSYS && errno != EPERM) {
    return std::nullopt;
  }
  if (read) {
    result.st.st_mode = extended.stx_mode;
    result.st.st_size = static_cast<off_t>(extended.stx_size);
    result.st.st_atime = static_cast<time_t>(extended.stx_atime.tv_sec);
    result.st.st_mtime = static_cast<time_t>(extended.stx_mtime.tv_sec);
    result.st.st_dev = makedev(extended.stx_dev_major, extended.stx_dev_minor);
    result.st.st_ino = extended.stx_ino;
    const bool has_birth_time = (extended.stx_mask & STATX_BTIME) != 0;
    result.created = static_cast<time_t>(has_birth_time ? extended.stx_btime.tv_sec
                                                        : extended.stx_ctime.tv_sec);
    return result;
  }
#endif
  if (stat(path.c_str(), &result.st) != 0) {
    return std::nullopt;
  }
  result.created = result.st.st_ctime;
#if defined(__APPLE__)
  if (kReadsBirthTime) {
    result.created = result.st.st_birthtimespec.tv_sec;
  }
#endif
  return result;
}

HostFileStat FromStat(std::filesystem::path name, const HostStatus& host) {
  const struct stat& st = host.st;
  HostFileStat info;
  info.name = std::move(name);
  info.directory = S_ISDIR(st.st_mode);
  info.size = info.directory ? 0 : static_cast<u64>(st.st_size);
  info.create_time = ToFileTime(host.created);
  info.access_time = ToFileTime(st.st_atime);
  info.write_time = ToFileTime(st.st_mtime);
  info.device = static_cast<u64>(st.st_dev);
  info.inode = static_cast<u64>(st.st_ino);
  return info;
}

/**
 * False when REX_FILE_FULL_TRANSFERS=0: a read or write is one host call, whose short count passes
 * for the whole result, and a full disk is an unnamed error (kill switch).
 */
bool MovesAllBytes() {
  static const bool kEnabled = ReadEnvSwitch("REX_FILE_FULL_TRANSFERS");
  return kEnabled;
}

rex::Error HostError(std::string_view what, const std::filesystem::path& path) {
  const bool full = errno == ENOSPC || errno == EDQUOT;
  return BuildError(
      full && MovesAllBytes() ? FileSystemError::kDiskFull : FileSystemError::kIO,
      std::format("{} '{}' failed, {}", what, string::PathToUTF8(path), std::strerror(errno)));
}

bool NoNativeExclusiveMove(int error) {
  return error == EINVAL || error == ENOSYS || error == ENOTSUP;
}

int MoveReplace(const std::filesystem::path& from, const std::filesystem::path& to) {
  return rename(from.c_str(), to.c_str()) == 0 ? 0 : errno;
}

int MoveNoReplace(const std::filesystem::path& from, const std::filesystem::path& to) {
#if defined(__linux__)
  if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) {
    return 0;
  }
  if (!NoNativeExclusiveMove(errno)) {
    return errno;
  }
#elif defined(__APPLE__)
  if (renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0) {
    return 0;
  }
  if (!NoNativeExclusiveMove(errno)) {
    return errno;
  }
#endif
  struct stat st{};
  if (lstat(from.c_str(), &st) != 0) {
    return errno;
  }
  if (!S_ISDIR(st.st_mode)) {
    if (link(from.c_str(), to.c_str()) == 0) {
      if (unlink(from.c_str()) == 0) {
        return 0;
      }
      const int error = errno;
      unlink(to.c_str());
      return error;
    }
    if (errno == EEXIST || !(errno == EPERM || errno == EMLINK || NoNativeExclusiveMove(errno))) {
      return errno;
    }
  }
  if (lstat(to.c_str(), &st) == 0) {
    return EEXIST;
  }
  return MoveReplace(from, to);
}

}  // namespace

HostFile::HostFile(Key /*key*/, std::filesystem::path path, NativeHandle native)
    : path_(std::move(path)), native_(native) {}

HostFile::~HostFile() {
  close(native_);
}

Result<std::unique_ptr<HostFile>> HostFile::OpenExisting(const std::filesystem::path& path,
                                                         Access access) {
  constexpr Access kReadRights = Access::kReadAccess | Access::kAllAccess | Access::kReadData;
  constexpr Access kWriteRights =
      Access::kWriteAccess | Access::kAllAccess | Access::kWriteData | Access::kAppendData;
  const bool want_read = (access & kReadRights) != Access::kNone;
  const bool want_write = (access & kWriteRights) != Access::kNone;
  int mode = O_RDONLY;
  if (want_read && want_write) {
    mode = O_RDWR;
  } else if (want_write) {
    mode = O_WRONLY;
  }
  const int handle = open(path.c_str(), mode);
  if (handle == -1) {
    const int error = errno;
    FileSystemError code = FileSystemError::kIO;
    if (error == ENOENT || error == ENOTDIR) {
      code = FileSystemError::kNotFound;
    } else if (error == EACCES || error == EPERM || error == EROFS) {
      code = FileSystemError::kAccessDenied;
    } else if (error == ETXTBSY) {
      code = FileSystemError::kSharingViolation;
    }
    return Err<std::unique_ptr<HostFile>>(
        BuildError(code, std::format("cannot open host file '{}', {}", string::PathToUTF8(path),
                                     std::strerror(error))));
  }
  return std::make_unique<HostFile>(Key{}, path, handle);
}

Result<size_t> HostFile::Read(u64 offset, std::span<u8> buffer) {
  if (MovesAllBytes()) {
    const std::optional<size_t> moved =
        TransferAll(buffer.size(), [&](size_t done, size_t left) {
          return pread(native_, buffer.data() + done, left, static_cast<off_t>(offset + done));
        });
    if (!moved) {
      return Err<size_t>(HostError("read", path_));
    }
    return *moved;
  }
  const ssize_t count = pread(native_, buffer.data(), buffer.size(), static_cast<off_t>(offset));
  if (count < 0) {
    return Err<size_t>(HostError("read", path_));
  }
  return static_cast<size_t>(count);
}

Result<size_t> HostFile::Write(u64 offset, std::span<const u8> buffer) {
  if (MovesAllBytes()) {
    if (!WriteAll(buffer.size(), [&](size_t done, size_t left) {
          return pwrite(native_, buffer.data() + done, left, static_cast<off_t>(offset + done));
        })) {
      return Err<size_t>(HostError("write", path_));
    }
    return buffer.size();
  }
  const ssize_t count = pwrite(native_, buffer.data(), buffer.size(), static_cast<off_t>(offset));
  if (count < 0) {
    return Err<size_t>(HostError("write", path_));
  }
  return static_cast<size_t>(count);
}

Result<void> HostFile::SetLength(u64 length) {
  if (ftruncate(native_, static_cast<off_t>(length)) < 0) {
    return Err(HostError("set length of", path_));
  }
  return Ok();
}

Result<void> HostFile::Flush() const {
  if (fsync(native_) < 0) {
    return Err(HostError("flush", path_));
  }
  return Ok();
}

[[nodiscard]] Result<void> HostCreateNew(const std::filesystem::path& path) {
  const int handle = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
  if (handle == -1) {
    const int error = errno;
    FileSystemError code = FileSystemError::kIO;
    if (error == EEXIST) {
      code = FileSystemError::kExists;
    } else if (error == EACCES || error == EPERM || error == EROFS) {
      code = FileSystemError::kAccessDenied;
    }
    return Err(BuildError(code, std::format("cannot create host file '{}', {}",
                                            string::PathToUTF8(path), std::strerror(error))));
  }
  close(handle);
  return Ok();
}

[[nodiscard]] Result<void> HostMove(const std::filesystem::path& from,
                                    const std::filesystem::path& to, bool replace_existing) {
  const int error = replace_existing ? MoveReplace(from, to) : MoveNoReplace(from, to);
  if (error == 0) {
    return Ok();
  }
  FileSystemError code = FileSystemError::kIO;
  if (error == EEXIST || error == ENOTEMPTY) {
    code = FileSystemError::kExists;
  } else if (error == EACCES || error == EPERM || error == EROFS) {
    code = FileSystemError::kAccessDenied;
  } else if (error == EXDEV) {
    code = FileSystemError::kNotSameDevice;
  }
  return Err(BuildError(code, std::format("cannot move '{}' to '{}', {}", string::PathToUTF8(from),
                                          string::PathToUTF8(to), std::strerror(error))));
}

std::optional<HostFileStat> HostStat(const std::filesystem::path& path) {
  const std::optional<HostStatus> host = ReadStat(path);
  if (!host) {
    return std::nullopt;
  }
#if REX_PLATFORM_MAC
  // canonical returns the name as the folder stores it, which path.filename() does not on macOS.
  std::error_code ec;
  if (const std::filesystem::path stored = std::filesystem::canonical(path, ec); !ec) {
    return FromStat(stored.filename(), *host);
  }
#endif
  return FromStat(path.filename(), *host);
}

std::vector<HostFileStat> HostList(const std::filesystem::path& path) {
  std::vector<HostFileStat> result;
  DIR* dir = opendir(path.c_str());
  if (!dir) {
    return result;
  }
  while (const dirent* entry = readdir(dir)) {
    if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0) {
      continue;
    }
    if (const auto host = ReadStat(path / entry->d_name)) {
      result.push_back(FromStat(entry->d_name, *host));
    }
  }
  closedir(dir);
  return result;
}

}  // namespace rex::filesystem
