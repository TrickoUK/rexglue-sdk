/**
 * @file        xam/save_sets.cpp
 * @brief       Named save sets (SAVE-MANAGEMENT-PLAN.md sections 2, 3, 5 and 6) and the import of
 *              console saves into a save tree, usable before a title loads
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "xam/save_sets.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <format>
#include <fstream>
#include <random>
#include <sstream>
#include <system_error>
#include <thread>
#include <utility>

#include <toml++/toml.hpp>

#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_system_factory.h>
#include <rex/filesystem/stfs.h>
#include <rex/kernel/types/content.h>
#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/string/text.h>
#include <rex/xam/device.h>
#include <rex/xam/user_profile.h>

#include "base/platform/host_file_sync.h"
#include "xam/content_manager.h"

namespace rex::saves {

namespace {

constexpr std::string_view kStoreFile = "store.toml";
constexpr std::string_view kSwitchFile = "switch.toml";
constexpr std::string_view kSetFile = "set.toml";
constexpr std::string_view kDataDir = "data";
constexpr std::string_view kCentralStateFile = "central.toml";  // in the user folder's saves/
constexpr std::string_view kProfileFile = "profile.toml";       // set.toml of a central set
constexpr std::string_view kAchievementsDir = "achievements";
constexpr std::string_view kLockFile = ".lock";
constexpr std::string_view kTmpPrefix = ".tmp-";
constexpr std::string_view kBackupsDir = "backups";
constexpr std::string_view kDeletedSetsDir = "deleted-sets";
constexpr std::string_view kConflictDir = "switch-conflict";
constexpr std::string_view kImportDoneDir = "done";
constexpr std::string_view kSavedGameDir = "00000001";
constexpr size_t kImportBackupsKept = 10;
constexpr i64 kFormat = 1;

// ---- test faults ----

std::atomic<i32> g_fault{-1};
std::atomic<i32> g_steps{0};

// One step of an operation; the test hook stops the operation here, as a crash would.
Result<void> Step(std::string_view what) {
  const i32 limit = g_fault.load();
  if (limit >= 0 && g_steps.load() >= limit) {
    return Err(ErrorCategory::kIO, std::format("stopped before {} (test fault)", what));
  }
  g_steps.fetch_add(1);
  return Ok();
}

// ---- names and times ----

bool IsHex(std::string_view text) {
  return std::ranges::all_of(text, [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  });
}

// A set's folder name: what this code makes (main, a time stamp with a number) and anything
// plain a person could have made by hand. Never "." first: temporary and lock entries.
bool IsSetId(std::string_view id) {
  return !id.empty() && id.size() <= 64 && id.front() != '.' && std::ranges::all_of(id, [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' ||
           c == '_';
  });
}

std::tm LocalTime(std::time_t time) {
  std::tm tm{};
#if REX_PLATFORM_WIN32
  localtime_s(&tm, &time);
#else
  localtime_r(&time, &tm);
#endif
  return tm;
}

std::string FormatTime(const std::tm& tm, const char* format) {
  char text[64];
  const size_t length = std::strftime(text, sizeof(text), format, &tm);
  return std::string(text, length);
}

std::string NowText() {
  return FormatTime(LocalTime(std::time(nullptr)), "%Y-%m-%d %H:%M:%S");
}

// A set made now.
SetInfo NewSetInfo(std::string id, std::string name, std::string source, std::string note) {
  SetInfo info;
  info.id = std::move(id);
  info.name = std::move(name);
  info.source = std::move(source);
  info.source_note = std::move(note);
  info.created = NowText();
  return info;
}

// To the millisecond, as the import backups are named: a name freed by pruning is not reused.
std::string StampNow() {
  return std::format("{:%Y%m%d-%H%M%S}", std::chrono::floor<std::chrono::milliseconds>(
                                             std::chrono::system_clock::now()));
}

// parent/stamp, with a number added when it is taken.
std::filesystem::path NewStampedPath(const std::filesystem::path& parent) {
  const std::string stamp = StampNow();
  std::filesystem::path path = parent / stamp;
  std::error_code ec;
  for (int i = 2; std::filesystem::exists(path, ec); ++i) {
    path = parent / std::format("{}-{:03}", stamp, i);
  }
  return path;
}

// "20261218-153012" as "2026-12-18 15:30:12", empty when the id is no stamp.
std::string StampText(std::string_view id) {
  if (id.size() < 15 || id[8] != '-' ||
      !std::ranges::all_of(id.substr(0, 8), [](char c) { return c >= '0' && c <= '9'; }) ||
      !std::ranges::all_of(id.substr(9, 6), [](char c) { return c >= '0' && c <= '9'; })) {
    return {};
  }
  return std::format("{}-{}-{} {}:{}:{}", id.substr(0, 4), id.substr(4, 2), id.substr(6, 2),
                     id.substr(9, 2), id.substr(11, 2), id.substr(13, 2));
}

// The first `count` characters of a UTF-8 text.
std::string FirstCharacters(std::string_view text, size_t count) {
  size_t seen = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    if ((static_cast<u8>(text[i]) & 0xC0) != 0x80) {
      if (seen == count) {
        return std::string(text.substr(0, i));
      }
      ++seen;
    }
  }
  return std::string(text);
}

// ---- files ----

void FlushTree(const std::filesystem::path& path);

// A move between file systems (the central folder may be on another drive): copied beside the
// target, flushed and renamed into place before the source goes.
std::error_code MoveAcross(const std::filesystem::path& from, const std::filesystem::path& to) {
  std::filesystem::path copy = to;
  copy += ".moving";
  std::error_code ec;
  std::filesystem::remove_all(copy, ec);
  std::filesystem::copy(
      from, copy,
      std::filesystem::copy_options::recursive | std::filesystem::copy_options::copy_symlinks, ec);
  if (!ec) {
    FlushTree(copy);
    std::filesystem::rename(copy, to, ec);
  }
  if (!ec) {
    (void)platform::detail::FlushHostEntry(to.parent_path());  // before the source goes
  }
  if (ec) {
    std::error_code removed;
    std::filesystem::remove_all(copy, removed);
    return ec;
  }
  std::filesystem::remove_all(from, ec);
  if (ec) {
    REXSYS_WARN("save sets: '{}' was copied to '{}' and cannot be removed, {}",
                rex::string::PathToUTF8(from), rex::string::PathToUTF8(to), ec.message());
  }
  return {};
}

std::error_code RenameNow(const std::filesystem::path& from, const std::filesystem::path& to) {
  std::error_code ec;
  std::filesystem::create_directories(to.parent_path(), ec);
  if (ec) {
    return ec;
  }
  // A folder held by another program (Windows) is retried for a moment.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  for (;;) {
    std::error_code moved;
    std::filesystem::rename(from, to, moved);
#if REX_PLATFORM_WIN32
    if (moved && std::chrono::steady_clock::now() < deadline &&
        moved.category() == std::system_category() && (moved.value() == 5 || moved.value() == 32)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }
#else
    (void)deadline;
#endif
    if (moved == std::errc::cross_device_link) {
      return MoveAcross(from, to);
    }
    return moved;
  }
}

bool Exists(const std::filesystem::path& path) {
  std::error_code ec;
  return std::filesystem::exists(std::filesystem::symlink_status(path, ec));
}

bool IsDirectory(const std::filesystem::path& path) {
  std::error_code ec;
  return std::filesystem::is_directory(path, ec);
}

bool IsEmptyDirectory(const std::filesystem::path& path) {
  std::error_code ec;
  return std::filesystem::is_directory(path, ec) && std::filesystem::is_empty(path, ec) && !ec;
}

Result<void> MoveEntry(const std::filesystem::path& from, const std::filesystem::path& to) {
  if (Exists(to)) {
    // rename() would replace an empty folder or a file without a word.
    return Err(ErrorCategory::kIO,
               std::format("'{}' is already there", rex::string::PathToUTF8(to)));
  }
  if (const std::error_code ec = RenameNow(from, to)) {
    return Err(ErrorCategory::kIO,
               std::format("cannot move '{}' to '{}', {}", rex::string::PathToUTF8(from),
                           rex::string::PathToUTF8(to), ec.message()));
  }
  return Ok();
}

Result<void> WriteText(const std::filesystem::path& path, std::string_view text) {
  return platform::detail::WriteHostFileToDisk(path, text);
}

std::optional<toml::table> ReadToml(const std::filesystem::path& path, std::string* why) {
  auto bytes = platform::ReadHostFile(path);
  if (!bytes) {
    if (why) {
      *why = "cannot be read";
    }
    return std::nullopt;
  }
  try {
    return toml::parse(
        std::string_view(reinterpret_cast<const char*>(bytes->data()), bytes->size()));
  } catch (const toml::parse_error& error) {
    if (why) {
      *why = std::string(error.description());
    }
    return std::nullopt;
  }
}

// Makes a tree durable before it is renamed into place: every file and folder, the folders last.
void FlushTree(const std::filesystem::path& path) {
  std::error_code ec;
  if (std::filesystem::is_regular_file(path, ec)) {
    (void)platform::detail::FlushHostEntry(path);
    return;
  }
  std::vector<std::filesystem::path> folders{path};
  const std::filesystem::recursive_directory_iterator end;
  for (std::filesystem::recursive_directory_iterator it(path, ec); !ec && it != end;
       it.increment(ec)) {
    std::error_code entry_ec;
    if (it->is_directory(entry_ec)) {
      folders.push_back(it->path());
    } else if (it->is_regular_file(entry_ec) && !platform::detail::FlushHostEntry(it->path())) {
      REXSYS_WARN("save sets: '{}' could not be flushed to disk",
                  rex::string::PathToUTF8(it->path()));
    }
  }
  for (const std::filesystem::path& folder : folders) {
    (void)platform::detail::FlushHostEntry(folder);
  }
}

// Makes renames in these folders durable (a missing folder is skipped).
void FlushFolders(std::initializer_list<std::filesystem::path> folders) {
  for (const std::filesystem::path& folder : folders) {
    if (IsDirectory(folder)) {
      (void)platform::detail::FlushHostEntry(folder);
    }
  }
}

std::string TomlText(const toml::table& table) {
  std::ostringstream text;
  text << table;
  text << '\n';
  return text.str();
}

u64 TreeSize(const std::filesystem::path& path) {
  u64 size = 0;
  std::error_code ec;
  if (std::filesystem::is_regular_file(path, ec)) {
    return std::filesystem::file_size(path, ec);
  }
  const std::filesystem::recursive_directory_iterator end;
  for (std::filesystem::recursive_directory_iterator it(
           path, std::filesystem::directory_options::skip_permission_denied, ec);
       !ec && it != end; it.increment(ec)) {
    std::error_code file_ec;
    if (it->is_regular_file(file_ec)) {
      size += it->file_size(file_ec);
    }
  }
  return size;
}

// Entries of a folder, by name, sorted.
std::vector<std::string> ListNames(const std::filesystem::path& folder) {
  std::vector<std::string> names;
  std::error_code ec;
  const std::filesystem::directory_iterator end;
  for (std::filesystem::directory_iterator it(folder, ec); !ec && it != end; it.increment(ec)) {
    names.push_back(rex::string::PathToUTF8(it->path().filename()));
  }
  std::ranges::sort(names);
  return names;
}

// Keeps the newest `kept` of the folders of `parent` named as a time stamp, `keep` (the one just
// made, whatever the clock said when it was named) counted among them; others names stay.
void PruneStamped(const std::filesystem::path& parent, size_t kept,
                  const std::filesystem::path& keep = {}) {
  if (!keep.empty() && kept > 0) {
    --kept;
  }
  std::vector<std::filesystem::path> folders;
  for (const std::string& name : ListNames(parent)) {
    if (parent / name != keep && name.size() > 8 && name[8] == '-' &&
        std::ranges::all_of(name.substr(0, 8), [](char c) { return c >= '0' && c <= '9'; })) {
      folders.push_back(parent / name);
    }
  }
  if (folders.size() <= kept) {
    return;
  }
  std::ranges::sort(folders);
  std::error_code ec;
  for (size_t i = 0; i + kept < folders.size(); ++i) {
    std::filesystem::remove_all(folders[i], ec);
  }
}

// ---- the switch ----

std::filesystem::path SavesDirOf(const std::filesystem::path& root) {
  return root / kSavesDirName;
}

struct Journal {
  std::string from;
  std::string to;
  bool unpark = false;
  std::vector<std::string> park_names;
  std::vector<std::string> unpark_names;
};

std::string JournalText(const Journal& journal) {
  toml::table table;
  table.insert("format", kFormat);
  table.insert("from", journal.from);
  table.insert("to", journal.to);
  table.insert("step", journal.unpark ? "unpark" : "park");
  toml::array park;
  for (const std::string& name : journal.park_names) {
    park.push_back(name);
  }
  toml::array unpark;
  for (const std::string& name : journal.unpark_names) {
    unpark.push_back(name);
  }
  table.insert("park", std::move(park));
  table.insert("unpark", std::move(unpark));
  return TomlText(table);
}

std::optional<Journal> ReadJournal(const std::filesystem::path& path, std::string* why) {
  const std::optional<toml::table> table = ReadToml(path, why);
  if (!table) {
    return std::nullopt;
  }
  Journal journal;
  journal.from = (*table)["from"].value_or<std::string>("");
  journal.to = (*table)["to"].value_or<std::string>("");
  const std::string step = (*table)["step"].value_or<std::string>("");
  journal.unpark = step == "unpark";
  const auto names = [](const toml::node_view<const toml::node>& node,
                        std::vector<std::string>& out) {
    if (const toml::array* array = node.as_array()) {
      for (const toml::node& item : *array) {
        if (const auto text = item.value<std::string>(); text && IsSetPathName(*text)) {
          out.push_back(*text);
        }
      }
    }
  };
  names((*table)["park"], journal.park_names);
  names((*table)["unpark"], journal.unpark_names);
  if (!IsSetId(journal.from) || !IsSetId(journal.to) || (step != "park" && step != "unpark")) {
    if (why) {
      *why = "it names no sets or step";
    }
    return std::nullopt;
  }
  return journal;
}

// Moves one set path of a switch. A path already moved is skipped. One found at both ends is never
// overwritten or dropped: the copy the journal moves is the one that belongs there (parking: the
// live files; unparking: the set's own), so whatever is in its way goes to
// backups/switch-conflict/ first. Switch refuses to start with such leftovers; this covers files
// put there by hand while a switch was cut off.
Result<void> MoveForSwitch(const std::filesystem::path& root, const std::filesystem::path& from,
                           const std::filesystem::path& to,
                           std::optional<std::filesystem::path>& conflict_dir) {
  if (!Exists(from)) {
    return Ok();
  }
  if (Exists(to)) {
    if (!conflict_dir) {
      conflict_dir = NewStampedPath(root / kBackupsDir / kConflictDir);
    }
    const std::filesystem::path aside = *conflict_dir / to.filename();
    REXSYS_WARN(
        "save sets: '{}' is at both ends of the switch; '{}' is kept in '{}' and '{}' moves "
        "in its place",
        rex::string::PathToUTF8(to.filename()), rex::string::PathToUTF8(to),
        rex::string::PathToUTF8(aside), rex::string::PathToUTF8(from));
    REX_TRY_VOID(MoveEntry(to, aside));
    // backups/switch-conflict/<stamp> was made for it: its entry is on disk too.
    FlushFolders(
        {conflict_dir->parent_path().parent_path(), conflict_dir->parent_path(), *conflict_dir});
  }
  return MoveEntry(from, to);
}

// True when there is a file anywhere under a folder, and when that cannot be told.
bool HasFiles(const std::filesystem::path& folder) {
  std::error_code ec;
  const std::filesystem::file_status status = std::filesystem::symlink_status(folder, ec);
  if (status.type() == std::filesystem::file_type::not_found) {
    return false;
  }
  if (ec || status.type() != std::filesystem::file_type::directory) {
    return true;
  }
  const std::filesystem::recursive_directory_iterator end;
  for (std::filesystem::recursive_directory_iterator it(folder, ec); !ec && it != end;
       it.increment(ec)) {
    std::error_code entry_ec;
    if (it->symlink_status(entry_ec).type() != std::filesystem::file_type::directory) {
      return true;
    }
  }
  return static_cast<bool>(ec);
}

// The one decision of "has this set been played", which locks its player name: a game may keep the
// name inside its saves. In doubt, yes. has_files is asked only where the files decide.
template <typename HasFilesFn>
bool IsPlayed(const SetInfo& info, const HasFilesFn& has_files) {
  if (info.metadata_damaged || info.used || !info.last_played.empty()) {
    return true;
  }
  // An import or a copy holds files before it is ever played. The active one has been made so for
  // a start, so it counts even when the mark did not get written.
  if (info.source == "console-import") {
    return info.active && has_files();
  }
  // "existing": the saves that were there before save sets, or none on a game's first start.
  if (info.source == "new" || info.source == "existing") {
    return has_files();
  }
  if (info.source == "copy") {
    // Duplicate writes a player name, and used for a played source. A copy without the name was
    // made before that, and may hold the saves of a played set.
    return (info.active || info.player_name.empty()) && has_files();
  }
  return true;  // Recovered ones, anything else.
}

Result<void> WriteStoreFile(const std::filesystem::path& root, std::string_view active) {
  toml::table table;
  table.insert("format", kFormat);
  table.insert("active", std::string(active));
  return WriteText(SavesDirOf(root) / kStoreFile, TomlText(table));
}

// Carries out a switch from its journal: the moves still to do, the store, the journal's removal.
// Faults are taken only when `faults` is set (a switch at Play; never the finishing at a start).
Result<void> RunJournal(const std::filesystem::path& root, Journal journal, bool faults) {
  const std::filesystem::path saves = SavesDirOf(root);
  const std::filesystem::path journal_path = saves / kSwitchFile;
  const auto step = [faults](std::string_view what) { return faults ? Step(what) : Ok(); };
  std::optional<std::filesystem::path> conflict_dir;
  if (!journal.unpark) {
    for (const std::string& name : journal.park_names) {
      REX_TRY_VOID(step("a park move"));
      REX_TRY_VOID(
          MoveForSwitch(root, root / name, saves / journal.from / kDataDir / name, conflict_dir));
    }
    journal.unpark = true;
    // The park moves are on disk before the journal says they are done (the data/ folder they
    // made too).
    FlushFolders({root, saves / journal.from, saves / journal.from / kDataDir});
    REX_TRY_VOID(step("the journal's second step"));
    REX_TRY_VOID(WriteText(journal_path, JournalText(journal)));
  }
  for (const std::string& name : journal.unpark_names) {
    REX_TRY_VOID(step("an unpark move"));
    REX_TRY_VOID(
        MoveForSwitch(root, saves / journal.to / kDataDir / name, root / name, conflict_dir));
  }
  // The moves are made durable before the store says they are done and the journal goes.
  FlushFolders({root, saves / journal.from / kDataDir, saves / journal.to / kDataDir});
  REX_TRY_VOID(step("the store"));
  REX_TRY_VOID(WriteStoreFile(root, journal.to));
  FlushFolders({saves});
  REX_TRY_VOID(step("the journal's removal"));
  std::error_code ec;
  std::filesystem::remove(journal_path, ec);
  if (ec) {
    return Err(
        ErrorCategory::kIO,
        std::format("cannot remove '{}', {}", rex::string::PathToUTF8(journal_path), ec.message()));
  }
  FlushFolders({saves});
  // Left empty by the moves; a name that is no set path stays in it, and so does the folder.
  const std::filesystem::path to_data = saves / journal.to / kDataDir;
  if (IsEmptyDirectory(to_data)) {
    std::filesystem::remove(to_data, ec);
  }
  return Ok();
}

Result<bool> FinishLocked(const std::filesystem::path& root) {
  const std::filesystem::path journal_path = SavesDirOf(root) / kSwitchFile;
  if (!Exists(journal_path)) {
    return false;
  }
  std::string why;
  std::optional<Journal> journal = ReadJournal(journal_path, &why);
  if (!journal) {
    // Nothing tells which moves are left, and the user folder may hold half of each set: nothing
    // is moved and nothing starts on it. Every file is still in one place or the other.
    REXSYS_ERROR("save sets: the switch journal '{}' is not read ({}); nothing is moved",
                 rex::string::PathToUTF8(journal_path), why);
    return Err<bool>(
        ErrorCategory::kFormat,
        std::format("the save set switch journal '{}' cannot be read ({}). The saves are all "
                    "kept, live in '{}' or parked in '{}'; put them back by hand and remove "
                    "the journal",
                    rex::string::PathToUTF8(journal_path), why, rex::string::PathToUTF8(root),
                    rex::string::PathToUTF8(SavesDirOf(root))));
  }
  REX_TRY_VOID(RunJournal(root, *journal, false));
  REXSYS_INFO("save sets: finished the switch from '{}' to '{}' that was cut off", journal->from,
              journal->to);
  return true;
}

Result<platform::InstanceLock> TakeLock(const std::filesystem::path& root, f64 wait_seconds) {
  const std::filesystem::path saves = SavesDirOf(root);
  std::error_code ec;
  std::filesystem::create_directories(saves, ec);
  if (ec) {
    return Err<platform::InstanceLock>(
        ErrorCategory::kIO,
        std::format("cannot create '{}', {}", rex::string::PathToUTF8(saves), ec.message()));
  }
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::duration<f64>(std::max(wait_seconds, 0.0));
  for (;;) {
    auto lock = platform::InstanceLock::AcquireFile(saves / kLockFile);
    if (lock) {
      return lock;
    }
    if (!platform::InstanceLock::IsHeldElsewhere(lock.error())) {
      // Cannot be locked at all (no permission, a read-only disk): no one else can either.
      return Err<platform::InstanceLock>(lock.error());
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      // Kept as the platform's "held" error, so IsInUse tells it apart.
      Error held = lock.error();
      held.message = "save sets are in use by another game window";
      return Err<platform::InstanceLock>(std::move(held));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}

// ---- import ----

// Every file of a folder of save packages but those in its done/, sorted.
std::vector<std::filesystem::path> ListDropFiles(const std::filesystem::path& folder) {
  const std::filesystem::path done_root = folder / kImportDoneDir;
  std::vector<std::filesystem::path> files;
  std::error_code ec;
  const std::filesystem::recursive_directory_iterator end;
  for (std::filesystem::recursive_directory_iterator it(
           folder, std::filesystem::directory_options::skip_permission_denied, ec);
       !ec && it != end; it.increment(ec)) {
    std::error_code file_ec;
    if (it->path() == done_root) {
      it.disable_recursion_pending();
    } else if (it->is_regular_file(file_ec)) {
      files.push_back(it->path());
    }
  }
  if (ec && ec != std::errc::no_such_file_or_directory) {
    REXSYS_WARN("save import: listing of '{}' stopped, {}", rex::string::PathToUTF8(folder),
                ec.message());
  }
  std::ranges::sort(files);
  return files;
}

// Removes what imports cut off part way (a crash, a kill) left behind. An hour old, so another
// process's import is not taken from under it.
void RemoveStale(const std::filesystem::path& folder, std::string_view prefix) {
  std::error_code ec;
  std::vector<std::filesystem::path> stale;
  const auto limit = std::filesystem::file_time_type::clock::now() - std::chrono::hours(1);
  const std::filesystem::directory_iterator end;
  for (std::filesystem::directory_iterator it(folder, ec); !ec && it != end; it.increment(ec)) {
    if (!rex::string::PathToUTF8(it->path().filename()).starts_with(prefix)) {
      continue;
    }
    std::error_code time_ec;
    if (it->last_write_time(time_ec) < limit && !time_ec) {
      stale.push_back(it->path());
    }
  }
  for (const std::filesystem::path& path : stale) {
    std::filesystem::remove_all(path, ec);
  }
}

std::error_code RenameForImport(const std::filesystem::path& from,
                                const std::filesystem::path& to) {
  return RenameNow(from, to);
}

std::filesystem::path SaveFolderOf(const SaveTree& tree, u32 title_id, std::string_view name) {
  const std::filesystem::path parent = xam::detail::ResolveChain(
      tree.root, std::format("{:016X}", tree.xuid), std::format("{:08X}", title_id), kSavedGameDir);
  return platform::ResolveEntryCase(parent, name);
}

std::filesystem::path HeaderFileOf(const SaveTree& tree, u32 title_id, std::string_view name) {
  return xam::detail::ResolveChain(
      tree.root, std::format("{:016X}", tree.xuid), std::format("{:08X}", title_id),
      xam::detail::kGameContentHeaderDirName, kSavedGameDir, std::string(name) + ".header");
}

std::filesystem::path StagingOf(const SaveTree& tree) {
  return tree.staging.empty() ? tree.backups / "staging" : tree.staging;
}

// Replaces the save `data` names with the package's files, keeping the old one under
// `backup_dir`. Sets `backup` when there was an old save.
Result<void> ImportOnePackage(filesystem::IFileSystemFactory& files,
                              const std::filesystem::path& package_path,
                              const xam::PackageInfo& info,
                              const kernel::XCONTENT_AGGREGATE_DATA& data, const SaveTree& tree,
                              const SaveImportHooks& hooks, const std::filesystem::path& backup_dir,
                              std::filesystem::path& backup) {
  const u32 title_id = data.title_id;
  const std::string name = data.GetFileName();
  const std::filesystem::path save_path = SaveFolderOf(tree, title_id, name);
  const std::filesystem::path header_path = HeaderFileOf(tree, title_id, name);
  if (hooks.begin) {
    REX_TRY_VOID(hooks.begin(save_path, data));
  }
  const rex::ScopeGuard finish_import([&hooks, &save_path] {
    if (hooks.end) {
      hooks.end(save_path);
    }
  });
  const auto failed = [](std::string_view what, const std::error_code& ec) {
    return Err(filesystem::BuildError(filesystem::FileSystemError::kIO,
                                      std::format("{}, {}", what, ec.message())));
  };

  // Extracted outside the save tree, so a half written folder is never listed as a save.
  const std::filesystem::path staging = NewStampedPath(StagingOf(tree));
  std::error_code ec;
  const rex::ScopeGuard remove_staging([&staging] {
    std::error_code removed;
    std::filesystem::remove_all(staging, removed);
  });
  REX_TRY(std::unique_ptr<filesystem::IContainerImage> container,
          files.OpenContainer(package_path));
  std::filesystem::create_directories(staging.parent_path(), ec);
  REX_TRY_VOID(container->Extract(staging));
  if (!info.thumbnail.empty()) {
    if (auto written =
            platform::WriteHostFile(staging / xam::detail::kThumbnailFileName, info.thumbnail);
        !written) {
      REXSYS_WARN("the thumbnail write failed, {}", written.error().GetDescription());
    }
  }

  const std::filesystem::path old_save = backup_dir / kSavedGameDir / save_path.filename();
  const std::filesystem::path old_header =
      backup_dir / xam::detail::kGameContentHeaderDirName / kSavedGameDir / header_path.filename();
  bool save_moved = false;
  bool header_moved = false;
  bool placed = false;
  bool complete = false;
  const rex::ScopeGuard restore([&] {
    if (complete) {
      return;
    }
    std::error_code undo_ec;
    if (placed) {
      std::filesystem::remove_all(save_path, undo_ec);
      std::filesystem::remove(header_path, undo_ec);
    }
    if (save_moved && !RenameForImport(old_save, save_path)) {
      backup.clear();
    }
    if (header_moved) {
      if (const std::error_code back = RenameForImport(old_header, header_path)) {
        REXSYS_WARN("save import: the old header '{}' could not be put back, {}",
                    rex::string::PathToUTF8(old_header), back.message());
      }
    }
  });
  if (std::filesystem::exists(save_path, ec)) {
    if (const auto moved = RenameForImport(save_path, old_save)) {
      return failed("the old save cannot be moved to the backups", moved);
    }
    save_moved = true;
    backup = old_save;
  }
  if (std::filesystem::exists(header_path, ec)) {
    if (const auto moved = RenameForImport(header_path, old_header)) {
      return failed("the old save's header cannot be moved to the backups", moved);
    }
    header_moved = true;
  }
  if (const auto moved = RenameForImport(staging, save_path)) {
    return failed("the save cannot be moved into place", moved);
  }
  placed = true;
  // The header file is the content data, as ContentManager::WriteContentHeaderFile writes it.
  std::error_code dir_ec;
  std::filesystem::create_directories(header_path.parent_path(), dir_ec);
  const std::span<const u8> bytes(reinterpret_cast<const u8*>(&data), sizeof(data));
  if (dir_ec || !platform::WriteHostFile(header_path, bytes)) {
    return Err(filesystem::BuildError(filesystem::FileSystemError::kIO,
                                      "cannot write the save's header file"));
  }
  complete = true;
  return Ok();
}

}  // namespace

namespace testing {
void SetFaultAfterSteps(i32 steps) {
  g_fault.store(steps);
  g_steps.store(0);
}
i32 GetStepsTaken() {
  return g_steps.load();
}
}  // namespace testing

}  // namespace rex::saves

namespace rex {

u32 xam::detail::PackageLicenseMask(const filesystem::XContentHeader& header) {
  // Every entry's bits count, whatever its flags: packages ship entries with bits and flags 0 that
  // are meant to license their content (Xenia Canary and xenia-edge OR the bits of all 16 entries).
  // An unused entry (licensee type 0) has no bits. The licensee is not matched against a profile or
  // console: no console identity is modelled, so every entry is taken as the player's, as in Xenia.
  u32 mask = 0;
  for (const auto& license : header.licenses) {
    mask |= license.license_bits;
  }
  return mask;
}

}  // namespace rex

namespace rex::saves {

bool IsSetPathName(std::string_view name) {
  if (name.size() == 16 && IsHex(name)) {
    return name != "0000000000000000";
  }
  return name.size() == 8 && IsHex(name);
}

std::vector<std::string> ListSetPaths(const std::filesystem::path& root) {
  std::vector<std::string> names;
  for (std::string& name : ListNames(root)) {
    if (IsSetPathName(name) && IsDirectory(root / name)) {
      names.push_back(std::move(name));
    }
  }
  return names;
}

std::string TrimName(std::string_view name) {
  const size_t first = name.find_first_not_of(" \t");
  if (first == std::string_view::npos) {
    return {};
  }
  const size_t last = name.find_last_not_of(" \t");
  return std::string(name.substr(first, last - first + 1));
}

size_t CountCharacters(std::string_view text) {
  return static_cast<size_t>(
      std::ranges::count_if(text, [](char c) { return (static_cast<u8>(c) & 0xC0) != 0x80; }));
}

std::string CheckPlayerName(std::string_view name) {
  const std::string trimmed = TrimName(name);
  if (trimmed.empty()) {
    return "Enter a name.";
  }
  if (!std::ranges::all_of(trimmed, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == ' ';
      })) {
    return "Use letters, digits and spaces only.";
  }
  if (trimmed.size() > kMaxPlayerNameLength) {
    return std::format("A player name has at most {} characters.", kMaxPlayerNameLength);
  }
  return {};
}

std::string PlayerNameOf(const SetInfo& info) {
  if (!info.player_name.empty()) {
    return info.player_name;
  }
  return info.pending_player_name.empty() ? std::string(kDefaultPlayerName)
                                          : info.pending_player_name;
}

std::string PlayerNameRefusal(const SetInfo& info, bool editable_when_played) {
  if (info.metadata_damaged) {
    return std::string(kPlayerNameDamaged);
  }
  if (info.played && !editable_when_played) {
    return std::string(kPlayerNameLocked);
  }
  return {};
}

xam::PackageInfo BuildPackageInfo(const filesystem::XContentPackageHeader& header) {
  const filesystem::XContentMetadata& metadata = header.metadata;
  xam::PackageInfo info;
  info.title_id = metadata.execution_info.title_id;
  info.content_type = static_cast<kernel::XContentType>(metadata.content_type);
  for (u32 value = 1; value <= filesystem::XContentMetadata::kNumLanguagesV2; ++value) {
    const auto language = static_cast<kernel::XLanguage>(value);
    if (!filesystem::detail::FindLanguageSlot(language)) {
      continue;
    }
    std::u16string name = metadata.GetDisplayName(language);
    if (!name.empty()) {
      info.display_names.emplace(language, std::move(name));
    }
  }
  info.description = metadata.GetDescription(kernel::XLanguage::kEnglish);
  info.publisher = metadata.GetPublisher();
  std::copy(std::begin(header.header.content_id), std::end(header.header.content_id),
            info.content_id.begin());
  info.license_mask = xam::detail::PackageLicenseMask(header.header);
  info.profile_id = metadata.profile_id;
  const u32 thumbnail_size =
      std::min<u32>(metadata.thumbnail_size, static_cast<u32>(sizeof(metadata.thumbnail)));
  info.thumbnail.assign(metadata.thumbnail, metadata.thumbnail + thumbnail_size);
  return info;
}

WaitingImports ListWaitingImports(filesystem::IFileSystemFactory& files,
                                  const std::filesystem::path& folder, u32 title_id) {
  WaitingImports waiting;
  for (const std::filesystem::path& file : ListDropFiles(folder)) {
    const auto header = files.ReadPackageHeader(file);
    const std::string name = rex::string::PathToUTF8(file.filename());
    if (!header || header->metadata.execution_info.title_id != title_id ||
        static_cast<kernel::XContentType>(header->metadata.content_type) !=
            kernel::XContentType::kSavedGame ||
        name.size() > sizeof(kernel::XCONTENT_AGGREGATE_DATA::file_name_raw)) {
      ++waiting.ignored;
      continue;
    }
    if (std::ranges::any_of(waiting.packages, [&](const WaitingPackage& other) {
          return other.profile_id == header->metadata.profile_id &&
                 rex::string::utf8_equal_case(rex::string::PathToUTF8(other.path.filename()), name);
        })) {
      continue;  // The first by path is taken, as ImportSaves does.
    }
    WaitingPackage package;
    package.path = file;
    package.profile_id = header->metadata.profile_id;
    package.display_name =
        rex::string::ToUTF8(header->metadata.GetDisplayName(kernel::XLanguage::kEnglish));
    std::error_code ec;
    package.size = std::filesystem::file_size(file, ec);
    waiting.packages.push_back(std::move(package));
  }
  return waiting;
}

std::vector<xam::SaveImportEntry> ImportSavePackages(
    filesystem::IFileSystemFactory& files, const std::filesystem::path& source, bool consume,
    u32 title_id, const SaveTree& tree, const SaveImportHooks& hooks,
    const std::function<bool(const xam::PackageInfo&)>& accept, bool* changed_out) {
  using Outcome = xam::SaveImportEntry::Outcome;
  std::vector<xam::SaveImportEntry> result;
  std::error_code ec;
  const std::filesystem::file_status status = std::filesystem::status(source, ec);
  if (!std::filesystem::exists(status)) {
    if (!consume) {
      REXSYS_WARN("save import: '{}' does not exist", rex::string::PathToUTF8(source));
    }
    return result;
  }

  const bool is_folder = std::filesystem::is_directory(status);
  const std::filesystem::path base = is_folder ? source : source.parent_path();
  const std::filesystem::path done_root = base / kImportDoneDir;
  const std::vector<std::filesystem::path> package_files =
      is_folder ? ListDropFiles(source) : std::vector<std::filesystem::path>{source};

  const std::filesystem::path title_backups = tree.backups / std::format("{:08X}", title_id);
  std::optional<std::filesystem::path> backup_dir;
  std::optional<std::filesystem::path> done_dir;
  RemoveStale(StagingOf(tree), "");
  const rex::ScopeGuard remove_staging([&tree] {
    if (!tree.staging.empty()) {
      std::error_code removed;
      std::filesystem::remove(tree.staging, removed);  // only when empty
    }
  });
  // The saves imported in this run, name and file: two profiles' saves share a name.
  std::vector<std::pair<std::string, std::filesystem::path>> taken;
  bool changed = false;
  for (const std::filesystem::path& file : package_files) {
    auto header = files.ReadPackageHeader(file);
    if (!header) {
      continue;
    }
    xam::SaveImportEntry entry;
    entry.path = file;
    entry.info = BuildPackageInfo(*header);
    if (accept && !accept(entry.info)) {
      continue;
    }
    const std::string name = rex::string::PathToUTF8(file.filename());
    const auto first = std::ranges::find_if(
        taken, [&](const auto& save) { return rex::string::utf8_equal_case(save.first, name); });

    // Moves a package of the drop folder into done/, so that no later launch imports it.
    std::filesystem::path package = file;
    const auto consume_package = [&] {
      if (!consume) {
        return std::error_code();
      }
      if (!done_dir) {
        done_dir = NewStampedPath(done_root);
      }
      package = *done_dir / (is_folder ? file.lexically_relative(source) : file.filename());
      return RenameForImport(file, package);
    };

    if (entry.info.title_id != title_id) {
      entry.reason = std::format("it belongs to title {:08X}", entry.info.title_id);
    } else if (entry.info.content_type != kernel::XContentType::kSavedGame) {
      entry.reason =
          std::format("type {:08X} is not a saved game", static_cast<u32>(entry.info.content_type));
    } else if (name.size() > sizeof(kernel::XCONTENT_AGGREGATE_DATA::file_name_raw)) {
      entry.reason = "its file name is longer than a save name";
    } else if (first != taken.end()) {
      // Left in the drop folder it would be imported next launch, over the progress made since.
      entry.reason = std::format("'{}' has the same save name and was imported",
                                 rex::string::PathToUTF8(first->second));
      if (const std::error_code moved = consume_package()) {
        REXSYS_WARN("save import: '{}' could not be moved out of the drop folder, {}",
                    rex::string::PathToUTF8(file), moved.message());
      }
    } else {
      kernel::XCONTENT_AGGREGATE_DATA data;
      data.device_id = std::to_underlying(rex::xam::DummyDeviceID::kHDD);
      data.content_type = kernel::XContentType::kSavedGame;
      data.title_id = title_id;
      data.xuid = 0;
      data.SetFileName(name);
      const auto english = entry.info.display_names.find(kernel::XLanguage::kEnglish);
      data.SetDisplayName(english != entry.info.display_names.end() && !english->second.empty()
                              ? english->second
                              : rex::string::PathToUTF16(file.filename()));

      // Moved out of the drop folder first: a file that cannot be moved would be imported again
      // at every launch, over the progress made since.
      if (const std::error_code moved = consume_package()) {
        entry.reason = std::format("it cannot be moved to '{}', {}",
                                   rex::string::PathToUTF8(done_root), moved.message());
      } else {
        if (!backup_dir) {
          backup_dir = NewStampedPath(title_backups);
        }
        if (auto imported = ImportOnePackage(files, package, entry.info, data, tree, hooks,
                                             *backup_dir, entry.backup)) {
          entry.outcome = Outcome::kImported;
          taken.emplace_back(name, file);
          changed = true;
        } else {
          entry.outcome = Outcome::kFailed;
          entry.reason = imported.error().GetDescription();
          // Set only when the old save could not be put back.
          if (!entry.backup.empty()) {
            entry.reason +=
                std::format("; the old save is in '{}'", rex::string::PathToUTF8(entry.backup));
          }
          if (consume) {
            if (const std::error_code back = RenameForImport(package, file)) {
              REXSYS_WARN("save import: '{}' could not be put back in the drop folder, {}",
                          rex::string::PathToUTF8(file), back.message());
            }
          }
        }
      }
    }

    const std::string line =
        std::format("save import: '{}' title {:08X} profile {:016X}", rex::string::PathToUTF8(file),
                    entry.info.title_id, entry.info.profile_id);
    switch (entry.outcome) {
      case Outcome::kImported:
        REXSYS_INFO("{} imported{}", line,
                    entry.backup.empty() ? ""
                                         : std::format(", the old save is in '{}'",
                                                       rex::string::PathToUTF8(entry.backup)));
        break;
      case Outcome::kSkipped:
        REXSYS_INFO("{} skipped, {}", line, entry.reason);
        break;
      case Outcome::kFailed:
        REXSYS_WARN("{} failed, {}", line, entry.reason);
        break;
    }
    result.push_back(std::move(entry));
  }
  // A package that failed goes too once another of its name is in: retried at a later launch, it
  // would replace the save with the progress made since.
  for (xam::SaveImportEntry& entry : result) {
    if (!consume || entry.outcome != Outcome::kFailed) {
      continue;
    }
    const std::string name = rex::string::PathToUTF8(entry.path.filename());
    if (std::ranges::any_of(taken, [&](const auto& save) {
          return rex::string::utf8_equal_case(save.first, name);
        })) {
      if (!done_dir) {
        done_dir = NewStampedPath(done_root);
      }
      const std::filesystem::path to =
          *done_dir / (is_folder ? entry.path.lexically_relative(source) : entry.path.filename());
      if (const std::error_code moved = RenameForImport(entry.path, to)) {
        REXSYS_WARN("save import: '{}' cannot be moved away, {}",
                    rex::string::PathToUTF8(entry.path), moved.message());
      }
    }
  }
  if (changed) {
    if (std::error_code ec_backup; std::filesystem::exists(*backup_dir, ec_backup)) {
      PruneStamped(title_backups, kImportBackupsKept, *backup_dir);
    }
  }
  if (changed_out) {
    *changed_out = changed;
  }
  return result;
}

// Moves the packages a run imported out of the drop folder into done/, with this title's other
// saves of the same name (left there they would be imported again, over the progress made since),
// as ImportSavePackages does when it consumes. For an import whose saves land somewhere that must
// be in place first (a new save set): called once they are.
void ConsumeImported(const std::filesystem::path& source, u32 title_id,
                     const std::vector<xam::SaveImportEntry>& entries) {
  std::error_code ec;
  const bool is_folder = std::filesystem::is_directory(source, ec);
  const std::filesystem::path done_root =
      (is_folder ? source : source.parent_path()) / kImportDoneDir;
  std::vector<std::string> imported;
  for (const xam::SaveImportEntry& entry : entries) {
    if (entry.outcome == xam::SaveImportEntry::Outcome::kImported) {
      imported.push_back(rex::string::PathToUTF8(entry.path.filename()));
    }
  }
  std::optional<std::filesystem::path> done_dir;
  for (const xam::SaveImportEntry& entry : entries) {
    const std::string name = rex::string::PathToUTF8(entry.path.filename());
    const bool this_title = entry.info.title_id == title_id &&
                            entry.info.content_type == kernel::XContentType::kSavedGame;
    if (!this_title || !Exists(entry.path) ||
        !std::ranges::any_of(imported, [&](const std::string& taken) {
          return rex::string::utf8_equal_case(taken, name);
        })) {
      continue;
    }
    if (!done_dir) {
      done_dir = NewStampedPath(done_root);
    }
    const std::filesystem::path to =
        *done_dir / (is_folder ? entry.path.lexically_relative(source) : entry.path.filename());
    if (const std::error_code moved = RenameForImport(entry.path, to)) {
      REXSYS_WARN(
          "save import: '{}' cannot be moved out of the drop folder, {}; it is imported "
          "again at the next import",
          rex::string::PathToUTF8(entry.path), moved.message());
    }
  }
}

// ---- the central folder ----

namespace {

std::string RandomId() {
  std::random_device random;
  return std::format("{:08x}{:08x}", random(), random());
}

// What this machine knows of its central sets, in saves/central.toml of the user folder: another
// machine that shares the central folder may play another set.
struct CentralState {
  std::string origin; /**< This user folder, in the sets copied from it. */
  std::string folder; /**< The central folder, for messages. */
  std::string active;
  bool copied = false; /**< The sets of the user folder are in the central one. */
  i64 copied_write = 0; /**< LastWrite of the user folder then. */
};

Result<void> WriteCentralState(const std::filesystem::path& root, const CentralState& state) {
  toml::table table;
  table.insert("format", kFormat);
  table.insert("origin", state.origin);
  table.insert("folder", state.folder);
  table.insert("active", state.active);
  table.insert("copied", state.copied);
  table.insert("copied_write", state.copied_write);
  return WriteText(SavesDirOf(root) / kCentralStateFile, TomlText(table));
}

// Empty when there is none yet.
Result<std::optional<CentralState>> ReadCentralState(const std::filesystem::path& root) {
  const std::filesystem::path file = SavesDirOf(root) / kCentralStateFile;
  if (!Exists(file)) {
    return std::optional<CentralState>();
  }
  std::string why;
  const std::optional<toml::table> table = ReadToml(file, &why);
  if (!table) {
    // Taken as missing, the sets of the user folder would be copied a second time.
    return Err<std::optional<CentralState>>(
        ErrorCategory::kFormat,
        std::format("'{}' cannot be read ({})", rex::string::PathToUTF8(file), why));
  }
  CentralState state;
  state.origin = (*table)["origin"].value_or<std::string>("");
  state.folder = (*table)["folder"].value_or<std::string>("");
  state.active = (*table)["active"].value_or<std::string>("");
  state.copied = (*table)["copied"].value_or(false);
  state.copied_write = (*table)["copied_write"].value_or<i64>(0);
  return std::optional<CentralState>(std::move(state));
}

// When a file of a set was last written, as the file clock counts; 0 when it has none. Only compared
// for a change: a clock that was wrong once does not matter.
i64 LastWrite(const std::filesystem::path& root) {
  i64 newest = 0;
  std::vector<std::string> names = ListSetPaths(root);
  names.emplace_back(kAchievementsDir);
  for (const std::string& name : names) {
    std::error_code ec;
    const std::filesystem::recursive_directory_iterator end;
    for (std::filesystem::recursive_directory_iterator it(root / name, ec); !ec && it != end;
         it.increment(ec)) {
      std::error_code file_ec;
      const auto written = it->last_write_time(file_ec);
      if (!file_ec && it->is_regular_file(file_ec)) {
        const i64 count = static_cast<i64>(written.time_since_epoch().count());
        newest = newest == 0 ? count : std::max(newest, count);
      }
    }
  }
  return newest;
}

// Syncthing's conflict copies in a folder. The title does not see them (filesystem/host_layer.cpp).
size_t CountConflicts(const std::filesystem::path& folder) {
  size_t count = 0;
  std::error_code ec;
  const std::filesystem::recursive_directory_iterator end;
  for (std::filesystem::recursive_directory_iterator it(folder, ec); !ec && it != end;
       it.increment(ec)) {
    count += rex::string::PathToUTF8(it->path().filename()).contains(".sync-conflict-") ? 1 : 0;
  }
  return count;
}

}  // namespace

// ---- the store ----

SaveSetStore::SaveSetStore(std::filesystem::path root, platform::InstanceLock lock)
    : root_(std::move(root)), lock_(std::move(lock)) {}

SaveSetStore::~SaveSetStore() = default;

std::filesystem::path SaveSetStore::SavesDir() const {
  return IsCentral() ? central_ : SavesDirOf(root_);
}

std::filesystem::path SaveSetStore::SetDir(std::string_view id) const {
  return SavesDir() / rex::string::to_path(id);
}

std::filesystem::path SaveSetStore::SetFile(const std::filesystem::path& dir) const {
  return dir / (IsCentral() ? kProfileFile : kSetFile);
}

std::filesystem::path SaveSetStore::FilesDir(const SetInfo& info) const {
  if (IsCentral()) {
    return SetDir(info.id);
  }
  return info.id == active_ ? root_ : SetDir(info.id) / kDataDir;
}

std::filesystem::path SaveSetStore::NewFilesDir(const std::filesystem::path& dir) const {
  return IsCentral() ? dir : dir / kDataDir;
}

bool SaveSetStore::HasPendingSwitch(const std::filesystem::path& user_root) {
  return !user_root.empty() && Exists(SavesDirOf(user_root) / kSwitchFile);
}

Result<bool> SaveSetStore::FinishPendingSwitch(const std::filesystem::path& user_root,
                                               f64 lock_wait_seconds) {
  if (!HasPendingSwitch(user_root)) {
    return false;
  }
  REX_TRY(platform::InstanceLock lock, TakeLock(user_root, lock_wait_seconds));
  return FinishLocked(user_root);
}

Result<std::unique_ptr<SaveSetStore>> SaveSetStore::Open(const std::filesystem::path& user_root,
                                                         f64 lock_wait_seconds,
                                                         std::string_view default_player_name,
                                                         const std::filesystem::path& central) {
  using Store = std::unique_ptr<SaveSetStore>;
  if (user_root.empty()) {
    return Err<Store>(ErrorCategory::kConfig, "there is no user folder (app.user_root)");
  }
  REX_TRY(platform::InstanceLock lock, TakeLock(user_root, lock_wait_seconds));
  Store store(new SaveSetStore(user_root, std::move(lock)));
  if (CheckPlayerName(default_player_name).empty()) {
    store->default_player_name_ = TrimName(default_player_name);
  }
  if (!central.empty()) {
    store->central_ = central;
    if (auto opened = store->OpenCentral(); !opened) {
      return Err<Store>(opened.error());
    }
    return store;
  }
  if (auto finished = FinishLocked(user_root); !finished) {
    return Err<Store>(finished.error());
  }
  RemoveStale(store->SavesDir(), kTmpPrefix);
  if (auto repaired = store->Repair(); !repaired) {
    return Err<Store>(repaired.error());
  }
  return store;
}

std::string SaveSetStore::NewId(std::string_view name) const {
  if (IsCentral()) {
    // Another machine may make a set of the same name before the two folders are synchronised:
    // the random part keeps them apart.
    const std::string base = platform::SanitizeFolderName(name, "Profile");
    std::string id;
    do {
      id = std::format("{} [{}]", base, RandomId().substr(0, 8));
    } while (Exists(SetDir(id)));
    return id;
  }
  const std::string stamp = FormatTime(LocalTime(std::time(nullptr)), "%Y%m%d-%H%M%S");
  std::string id = stamp;
  for (int i = 2; Exists(SetDir(id)) || Exists(SavesDir() / (std::string(kTmpPrefix) + id)); ++i) {
    id = std::format("{}-{}", stamp, i);
  }
  return id;
}

Result<void> SaveSetStore::WriteSet(const std::filesystem::path& dir, const SetInfo& info,
                                    const std::string& extra) const {
  toml::table table;
  table.insert("format", kFormat);
  table.insert("name", info.name);
  table.insert("created", info.created);
  table.insert("source", info.source);
  if (!info.source_note.empty()) {
    table.insert("source_note", info.source_note);
  }
  if (!info.last_played.empty()) {
    table.insert("last_played", info.last_played);
  }
  if (!info.player_name.empty()) {
    table.insert("player_name", info.player_name);
  }
  if (info.used) {
    table.insert("used", true);
  }
  std::string text = TomlText(table);
  text += extra;
  return WriteText(SetFile(dir), text);
}

Result<void> SaveSetStore::WriteStore(std::string_view active) const {
  if (!IsCentral()) {
    return WriteStoreFile(root_, active);
  }
  CentralState state;
  REX_TRY(std::optional<CentralState> before, ReadCentralState(root_));
  if (before) {
    state = std::move(*before);
  }
  state.folder = rex::string::PathToUTF8(central_);
  state.active = active;
  return WriteCentralState(root_, state);
}

namespace {

std::string SourceNote(std::string_view source, std::string_view note) {
  if (!note.empty()) {
    return std::string(note);
  }
  if (source == "existing") {
    return "from this PC";
  }
  if (source == "console-import") {
    return "Xbox 360 import";
  }
  if (source == "recovered") {
    return "recovered";
  }
  return {};
}

// Reads one set's folder; empty when it is no set (no set.toml, no data/, not the active one).
std::optional<SetInfo> ReadSet(const std::filesystem::path& dir, const std::string& id, bool active,
                               bool central = false) {
  SetInfo info;
  info.id = id;
  info.active = active;
  const bool has_data = central ? !ListSetPaths(dir).empty() : IsDirectory(dir / kDataDir);
  info.data_missing = !active && !has_data;
  const std::filesystem::path file = dir / (central ? kProfileFile : kSetFile);
  if (Exists(file)) {
    std::string why;
    if (const std::optional<toml::table> table = ReadToml(file, &why)) {
      // Read before the name: a set with no name is rewritten from this by Rename.
      const std::string player = TrimName((*table)["player_name"].value_or<std::string>(""));
      if (CheckPlayerName(player).empty()) {
        info.player_name = player;
      }
      // Either key says played, whatever a hand put in it.
      info.used = table->contains("used") ||
                  (table->contains("last_played") &&
                   (*table)["last_played"].value_or<std::string>("").empty());
      const std::string name = TrimName((*table)["name"].value_or<std::string>(""));
      if (!name.empty()) {
        info.name = name;
        info.created = (*table)["created"].value_or<std::string>("");
        info.source = (*table)["source"].value_or<std::string>("");
        info.source_note =
            SourceNote(info.source, (*table)["source_note"].value_or<std::string>(""));
        info.last_played = (*table)["last_played"].value_or<std::string>("");
        return info;
      }
      why = "it has no name";
    }
    REXSYS_WARN("save sets: '{}' is not read ({}); listed as unnamed",
                rex::string::PathToUTF8(file), why);
    info.metadata_damaged = true;
    info.name = central ? id : std::format("Unnamed save ({})", id);
    info.created = StampText(id);
    return info;
  }
  if (!has_data && !active) {
    return std::nullopt;
  }
  info.metadata_damaged = true;
  std::string date = StampText(id);
  if (date.empty()) {
    std::error_code ec;
    const auto written = std::filesystem::last_write_time(dir, ec);
    if (!ec) {
      const auto system = std::chrono::clock_cast<std::chrono::system_clock>(written);
      date =
          FormatTime(LocalTime(std::chrono::system_clock::to_time_t(system)), "%Y-%m-%d %H:%M:%S");
    }
  }
  info.created = date;
  if (central) {
    info.name = id;
  } else {
    info.name = date.empty() ? std::format("Recovered save ({})", id)
                             : std::format("Recovered save {}", date.substr(0, 16));
  }
  info.source = "recovered";
  info.source_note = "recovered";
  return info;
}

}  // namespace

void SaveSetStore::Reload() {
  sets_.clear();
  for (const std::string& name : ListNames(SavesDir())) {
    const std::filesystem::path dir = SavesDir() / rex::string::to_path(name);
    if (!(IsCentral() ? name.front() != '.' : IsSetId(name)) || !IsDirectory(dir)) {
      continue;
    }
    if (std::optional<SetInfo> info = ReadSet(dir, name, name == active_, IsCentral())) {
      info->played = ReadPlayed(*info);
      // Not a set with files either, though never played: an import from before sets had player
      // names, which would count as played, and so as User, once active.
      if (!info->played && info->player_name.empty() && !HoldsFiles(*info)) {
        info->pending_player_name = default_player_name_;
      }
      sets_.push_back(std::move(*info));
    }
  }
  std::ranges::stable_sort(sets_, [](const SetInfo& a, const SetInfo& b) {
    const std::string& ka = a.last_played.empty() ? a.created : a.last_played;
    const std::string& kb = b.last_played.empty() ? b.created : b.last_played;
    return ka > kb;
  });
}

bool SaveSetStore::ReadPlayed(const SetInfo& info) const {
  return IsPlayed(info, [this, &info] { return HoldsFiles(info); });
}

bool SaveSetStore::HoldsFiles(const SetInfo& info) const {
  if (IsCentral()) {
    const std::filesystem::path dir = SetDir(info.id);
    return std::ranges::any_of(ListSetPaths(dir),
                               [&dir](const std::string& name) { return HasFiles(dir / name); });
  }
  // The active set's files are the live ones, but a cut-off switch may have left some parked.
  if (HasFiles(SetDir(info.id) / kDataDir)) {
    return true;
  }
  return info.id == active_ &&
         std::ranges::any_of(ListSetPaths(root_), [this](const std::string& name) {
           return HasFiles(root_ / name);
         });
}

Result<void> SaveSetStore::Repair() {
  const std::filesystem::path saves = SavesDir();
  std::string why;
  std::string active;
  const bool store_there = Exists(saves / kStoreFile);
  if (store_there) {
    if (const std::optional<toml::table> table = ReadToml(saves / kStoreFile, &why)) {
      active = (*table)["active"].value_or<std::string>("");
      if (!IsSetId(active)) {
        why = "it names no active set";
        active.clear();
      }
    }
  }
  // The folders that are sets, whatever the store says.
  std::vector<std::string> ids;
  for (const std::string& name : ListNames(saves)) {
    if (name == kStoreFile || name == kSwitchFile || name == kLockFile ||
        name.starts_with(kTmpPrefix)) {
      continue;
    }
    const std::filesystem::path dir = saves / name;
    if (IsSetId(name) && IsDirectory(dir) &&
        (Exists(dir / kSetFile) || IsDirectory(dir / kDataDir) || name == active)) {
      ids.push_back(name);
    } else {
      REXSYS_INFO("save sets: '{}' in '{}' is not a save set; left as it is", name,
                  rex::string::PathToUTF8(saves));
    }
  }

  if (active.empty() || !IsDirectory(SetDir(active))) {
    if (ids.empty()) {
      // The first use: today's folder is the set "Main save". Nothing moves.
      const std::string id = Exists(SetDir(kMainSetId)) ? NewId() : std::string(kMainSetId);
      SetInfo info = NewSetInfo(id, std::string(kMainSetName), "existing", {});
      REX_TRY_VOID(WriteSet(SetDir(id), info, {}));
      REX_TRY_VOID(WriteStore(id));
      active = id;
      REXSYS_INFO("save sets: registered the existing saves as '{}' ({})", info.name, id);
    } else {
      // A damaged store: the live saves belong to the set whose data is not parked, when that
      // is one set; otherwise they become a set of their own. Parked sets stay as they are.
      std::vector<std::string> unparked;
      for (const std::string& id : ids) {
        if (!IsDirectory(SetDir(id) / kDataDir)) {
          unparked.push_back(id);
        }
      }
      if (unparked.size() == 1) {
        active = unparked.front();
        REXSYS_WARN("save sets: the store is {} ({}); '{}', the one set not parked, is active",
                    store_there ? "not read" : "missing", why.empty() ? "no active set" : why,
                    active);
      } else {
        active = NewId();
        active_.clear();
        Reload();
        SetInfo info = NewSetInfo(active, UniqueName("Recovered active save"), "recovered", {});
        REX_TRY_VOID(WriteSet(SetDir(active), info, {}));
        REXSYS_WARN("save sets: the store is {} ({}); the saves in use are the set '{}' ({})",
                    store_there ? "not read" : "missing", why.empty() ? "no active set" : why,
                    info.name, active);
      }
      REX_TRY_VOID(WriteStore(active));
    }
  }
  active_ = active;
  // The active set's data is the live folder: a data/ left beside it after a cut-off switch is
  // removed when empty, and otherwise kept and reported.
  const std::filesystem::path active_data = SetDir(active_) / kDataDir;
  if (IsEmptyDirectory(active_data)) {
    std::error_code ec;
    std::filesystem::remove(active_data, ec);
  } else if (IsDirectory(active_data)) {
    REXSYS_WARN("save sets: the active set '{}' also has parked files in '{}'; left as they are",
                active_, rex::string::PathToUTF8(active_data));
  }
  Reload();
  return Ok();
}

Result<void> SaveSetStore::OpenCentral() {
  REX_TRY(std::optional<CentralState> known, ReadCentralState(root_));
  CentralState state = known ? std::move(*known) : CentralState{};
  Reload();
  if (!state.active.empty() && sets_.empty()) {
    return Err(ErrorCategory::kIO,
               std::format("this game's save sets were in '{}' and '{}' has none. If they are on "
                           "another drive, connect it; if they were moved, set saves.root to where "
                           "they are. To start again without them, remove '{}'",
                           state.folder, rex::string::PathToUTF8(central_),
                           rex::string::PathToUTF8(SavesDirOf(root_) / kCentralStateFile)));
  }
  std::error_code ec;
  std::filesystem::create_directories(central_, ec);
  if (ec) {
    return Err(ErrorCategory::kIO, std::format("cannot create '{}', {}",
                                               rex::string::PathToUTF8(central_), ec.message()));
  }
  RemoveStale(central_, kTmpPrefix);
  if (!state.copied) {
    if (state.origin.empty()) {
      // On disk before the first copy, which carries it: a copy cut off is not made twice.
      state.origin = RandomId();
      REX_TRY_VOID(WriteCentralState(root_, state));
    }
    REX_TRY_VOID(CopyLocalSets(state.origin));
    state.copied_write = LastWrite(root_);
    if (state.active.empty()) {
      state.active = active_;
    }
  } else if (LastWrite(root_) != state.copied_write) {
    REXSYS_WARN(
        "save sets: the saves in '{}' were changed after they were copied to the central folder; "
        "those changes are not in it",
        rex::string::PathToUTF8(root_));
  }
  active_.clear();
  Reload();
  if (sets_.empty()) {
    const SetInfo info = NewSetInfo(NewId(kMainSetName), std::string(kMainSetName), "new", {});
    REX_TRY_VOID(WriteSet(SetDir(info.id), info, {}));
    Reload();
    if (state.active.empty()) {
      state.active = info.id;
    }
  }
  for (const SetInfo& info : sets_) {
    if (const size_t conflicts = CountConflicts(SetDir(info.id)); conflicts > 0) {
      REXSYS_WARN(
          "save sets: '{}' was changed on two machines at once; {} conflict cop{} in '{}' that the "
          "game does not see",
          info.name, conflicts, conflicts == 1 ? "y" : "ies",
          rex::string::PathToUTF8(SetDir(info.id)));
    }
  }
  // Another machine's sets may be here: one is never played in place of the one played here.
  const SetInfo* playing = Find(state.active);
  const bool known_set = playing && playing->id == state.active;
  const std::string before = state.folder;
  if (!known_set) {
    choice_reason_ = state.active.empty() ? "no save set here was played on this machine yet"
                                          : "the one last played here is missing";
  } else if (playing->metadata_damaged) {
    choice_reason_ = "the details of the one last played here are missing or damaged";
  }
  if (!choice_reason_.empty()) {
    REXSYS_WARN("save sets: a set has to be chosen, {} (last played: '{}' in '{}'; {} in '{}')",
                choice_reason_, state.active, before, sets_.size(),
                rex::string::PathToUTF8(central_));
  }
  active_ = known_set ? state.active : sets_.front().id;  // else the one played last is offered
  const std::string folder = rex::string::PathToUTF8(central_);
  if (!state.copied || (choice_reason_.empty() && (state.active != active_ || before != folder))) {
    state.copied = true;
    if (choice_reason_.empty()) {
      state.folder = folder;
      state.active = active_;
    }
    REX_TRY_VOID(Step("the central state"));
    REX_TRY_VOID(WriteCentralState(root_, state));
  }
  Reload();
  REXSYS_INFO("save sets: {} in the central folder '{}'", sets_.size(), folder);
  return Ok();
}

Result<void> SaveSetStore::CopyLocalSets(std::string_view origin) {
  // Only what is there: a user folder never played from gets no store of its own.
  const bool any = Exists(SavesDirOf(root_) / kStoreFile) || HasPendingSwitch(root_) ||
                   HasFiles(root_ / kAchievementsDir) ||
                   std::ranges::any_of(ListSetPaths(root_), [this](const std::string& name) {
                     return HasFiles(root_ / name);
                   });
  if (!any) {
    return Ok();
  }
  SaveSetStore local(root_, std::move(lock_));
  const rex::ScopeGuard take_lock_back([&] { lock_ = std::move(local.lock_); });
  local.default_player_name_ = default_player_name_;
  REX_TRY_VOID(FinishLocked(root_));
  REX_TRY_VOID(local.Repair());

  // The sets of this user folder that an earlier start, cut off, has copied: by their id here. One
  // played here since then is copied again, beside the old copy.
  const auto find_copy = [&](const std::string& id, i64 last_write) -> std::string {
    const std::string from = std::format("{}/{}", origin, id);
    for (const SetInfo& info : sets_) {
      const std::optional<toml::table> table = ReadToml(SetFile(SetDir(info.id)), nullptr);
      if (table && (*table)["copied_from"].value_or<std::string>("") == from &&
          (*table)["copied_write"].value_or<i64>(0) == last_write) {
        return info.id;
      }
    }
    return {};
  };
  // With sets there already, from another machine, one that holds nothing adds nothing.
  const bool others = std::ranges::any_of(sets_, [&](const SetInfo& info) {
    const std::optional<toml::table> table = ReadToml(SetFile(SetDir(info.id)), nullptr);
    return !table || !(*table)["copied_from"].value_or<std::string>("").starts_with(origin);
  });
  std::string active;
  for (const SetInfo& source : local.sets_) {
    const i64 last_write = LastWrite(local.FilesDir(source));
    std::string id = find_copy(source.id, last_write);
    if (id.empty()) {
      const bool holds_files = local.HoldsFiles(source);
      const bool holds_achievements = source.active && HasFiles(root_ / kAchievementsDir);
      if (others && !holds_files && !holds_achievements) {
        continue;
      }
      id = NewId(source.name);
      const std::filesystem::path tmp = central_ / (std::string(kTmpPrefix) + id);
      const rex::ScopeGuard remove_tmp([&tmp] {
        std::error_code removed;
        std::filesystem::remove_all(tmp, removed);
      });
      std::error_code ec;
      std::filesystem::create_directories(tmp, ec);
      const std::filesystem::path from = local.FilesDir(source);
      const auto copy = [&](const std::filesystem::path& path) -> Result<void> {
        REX_TRY_VOID(Step("a copy into the central folder"));
        // Links are followed, as in Duplicate.
        std::filesystem::copy(path, tmp / path.filename(), std::filesystem::copy_options::recursive,
                              ec);
        if (ec) {
          return Err(ErrorCategory::kIO,
                     std::format("'{}' cannot be copied to '{}', {}", rex::string::PathToUTF8(path),
                                 rex::string::PathToUTF8(central_), ec.message()));
        }
        return Ok();
      };
      for (const std::string& name : ListSetPaths(from)) {
        REX_TRY_VOID(copy(from / name));
      }
      // They were shared by the sets of a game; each central set has its own.
      if (IsDirectory(root_ / kAchievementsDir)) {
        REX_TRY_VOID(copy(root_ / kAchievementsDir));
      }
      SetInfo info = source;
      info.id = id;
      info.name = UniqueName(source.name);
      info.used = source.played;
      info.player_name = source.pending_player_name.empty() ? PlayerNameOf(source) : std::string();
      if (info.source.empty()) {
        info.source = "recovered";
      }
      REX_TRY_VOID(WriteSet(tmp, info,
                            std::format("copied_from = \"{}/{}\"\ncopied_write = {}\n", origin,
                                        source.id, last_write)));
      FlushTree(tmp);
      REX_TRY_VOID(Step("a copied set's rename"));
      const std::filesystem::path to = SetDir(id);
      REX_TRY_VOID(MoveEntry(tmp, to));
      FlushFolders({central_});
      REXSYS_INFO("save sets: copied '{}' ({}) of the user folder to '{}'", source.name, source.id,
                  rex::string::PathToUTF8(to));
      Reload();
    }
    if (source.active) {
      active = id;
    }
  }
  active_ = active;
  return Ok();
}

const SetInfo* SaveSetStore::Find(std::string_view id_or_name) const {
  for (const SetInfo& info : sets_) {
    if (info.id == id_or_name) {
      return &info;
    }
  }
  const std::string trimmed = TrimName(id_or_name);
  for (const SetInfo& info : sets_) {
    if (rex::string::utf8_equal_case(info.name, trimmed)) {
      return &info;
    }
  }
  return nullptr;
}

std::string SaveSetStore::CheckName(std::string_view name, std::string_view except_id) const {
  const std::string trimmed = TrimName(name);
  if (trimmed.empty()) {
    return "Enter a name.";
  }
  if (CountCharacters(trimmed) > kMaxNameLength) {
    return std::format("A name has at most {} characters.", kMaxNameLength);
  }
  const SetInfo* own = nullptr;
  for (const SetInfo& info : sets_) {
    if (info.id == except_id) {
      own = &info;
    }
  }
  // Typed names are plain ASCII, which every font draws; a name edited into set.toml by hand
  // may hold more, and is accepted unchanged.
  const bool unchanged = own && own->name == trimmed;
  if (!unchanged && !std::ranges::all_of(trimmed, [](char c) { return c >= 0x20 && c < 0x7F; })) {
    return "Use letters, digits, spaces and the symbols on the keyboard.";
  }
  for (const SetInfo& info : sets_) {
    if (info.id != except_id && rex::string::utf8_equal_case(info.name, trimmed)) {
      return std::format("'{}' is taken.", info.name);
    }
  }
  return {};
}

std::string SaveSetStore::LabelOf(const SetInfo& info) const {
  // Two machines may each have made one before their folders were synchronised.
  const bool shared = IsCentral() && std::ranges::any_of(sets_, [&info](const SetInfo& other) {
                        return other.id != info.id &&
                               rex::string::utf8_equal_case(other.name, info.name);
                      });
  return shared ? info.id : info.name;
}

std::string SaveSetStore::UniqueName(std::string_view base) const {
  std::string name = FirstCharacters(TrimName(base), kMaxNameLength);
  const auto taken = [this](std::string_view candidate) {
    return std::ranges::any_of(sets_, [&](const SetInfo& info) {
      return rex::string::utf8_equal_case(info.name, candidate);
    });
  };
  if (!taken(name)) {
    return name;
  }
  for (int n = 2;; ++n) {
    const std::string suffix = std::format(" ({})", n);
    std::string candidate =
        TrimName(FirstCharacters(name, kMaxNameLength - suffix.size())) + suffix;
    if (!taken(candidate)) {
      return candidate;
    }
  }
}

std::string SaveSetStore::CheckCanAdd() const {
  if (sets_.size() >= kMaxSets) {
    return std::format("There are {} save sets, the most a game can have. Delete one first.",
                       kMaxSets);
  }
  return {};
}

u64 SaveSetStore::GetSize(std::string_view id) const {
  if (IsCentral() || id == active_) {
    const std::filesystem::path live = IsCentral() ? SetDir(id) : root_;
    u64 size = 0;
    for (const std::string& name : ListSetPaths(live)) {
      size += TreeSize(live / name);
    }
    return size;
  }
  return TreeSize(SetDir(id) / kDataDir);
}

Result<std::string> SaveSetStore::Create(std::string_view name, std::string_view player_name) {
  if (std::string why = CheckCanAdd(); !why.empty()) {
    return Err<std::string>(ErrorCategory::kConfig, std::move(why));
  }
  if (std::string why = CheckName(name); !why.empty()) {
    return Err<std::string>(ErrorCategory::kConfig, std::move(why));
  }
  if (std::string why = CheckPlayerName(player_name); !why.empty()) {
    return Err<std::string>(ErrorCategory::kConfig, std::move(why));
  }
  std::string id = NewId(TrimName(name));
  const std::filesystem::path tmp = SavesDir() / (std::string(kTmpPrefix) + id);
  std::error_code ec;
  std::filesystem::create_directories(NewFilesDir(tmp), ec);
  SetInfo info = NewSetInfo(id, TrimName(name), "new", {});
  info.player_name = TrimName(player_name);
  if (auto written = WriteSet(tmp, info, {}); !written || ec) {
    std::filesystem::remove_all(tmp, ec);
    return Err<std::string>(ErrorCategory::kIO, "the new save set cannot be written");
  }
  if (auto moved = MoveEntry(tmp, SetDir(id)); !moved) {
    std::filesystem::remove_all(tmp, ec);
    return Err<std::string>(moved.error());
  }
  REXSYS_INFO("save sets: created '{}' ({})", info.name, id);
  Reload();
  return id;
}

Result<std::string> SaveSetStore::Duplicate(std::string_view id, std::string_view name) {
  const SetInfo* source = Find(id);
  if (!source || source->id != id) {
    return Err<std::string>(ErrorCategory::kConfig, "that save set is gone");
  }
  if (std::string why = CheckCanAdd(); !why.empty()) {
    return Err<std::string>(ErrorCategory::kConfig, std::move(why));
  }
  if (std::string why = CheckName(name); !why.empty()) {
    return Err<std::string>(ErrorCategory::kConfig, std::move(why));
  }
  const u64 size = GetSize(id);
  std::error_code ec;
  const std::filesystem::space_info space = std::filesystem::space(SavesDir(), ec);
  if (!ec && space.available < size * 2) {
    return Err<std::string>(ErrorCategory::kIO,
                            "There is not enough free space to copy this save set.");
  }
  std::string new_id = NewId(TrimName(name));
  const std::filesystem::path tmp = SavesDir() / (std::string(kTmpPrefix) + new_id);
  const rex::ScopeGuard remove_tmp([&tmp] {
    std::error_code removed;
    std::filesystem::remove_all(tmp, removed);
  });
  std::filesystem::create_directories(NewFilesDir(tmp), ec);
  const std::filesystem::path from = FilesDir(*source);
  std::vector<std::string> names =
      IsCentral() || source->active ? ListSetPaths(from) : ListNames(from);
  if (IsCentral() && IsDirectory(from / kAchievementsDir)) {
    names.emplace_back(kAchievementsDir);
  }
  for (const std::string& entry : names) {
    // Links are followed: a copy holds the files themselves, never a link back into the source
    // set (a later write through it would change both). A link to nothing fails the copy.
    std::filesystem::copy(from / entry, NewFilesDir(tmp) / entry,
                          std::filesystem::copy_options::recursive, ec);
    if (ec) {
      return Err<std::string>(ErrorCategory::kIO,
                              std::format("'{}' cannot be copied, {}", entry, ec.message()));
    }
  }
  SetInfo info =
      NewSetInfo(new_id, TrimName(name), "copy", std::format("copy of {}", source->name));
  if (source->pending_player_name.empty()) {
    info.player_name = PlayerNameOf(*source);
  }  // else the copy waits for the default name as its source does
  info.used = ReadPlayed(*source);  // the lock goes with the saves, whatever it came from
  const std::string extra = std::format("source_set = \"{}\"\n", source->id);
  REX_TRY_VOID(WriteSet(tmp, info, extra));
  FlushTree(tmp);
  REX_TRY_VOID(MoveEntry(tmp, SetDir(new_id)));
  FlushFolders({SavesDir()});
  REXSYS_INFO("save sets: copied '{}' ({}) to '{}' ({})", source->name, source->id, info.name,
              new_id);
  Reload();
  return new_id;
}

Result<void> SaveSetStore::Rename(std::string_view id, std::string_view name) {
  const SetInfo* set = Find(id);
  if (!set || set->id != id) {
    return Err(ErrorCategory::kConfig, "that save set is gone");
  }
  if (std::string why = CheckName(name, id); !why.empty()) {
    return Err(ErrorCategory::kConfig, std::move(why));
  }
  const std::string old_name = set->name;
  const std::string trimmed = TrimName(name);
  const std::filesystem::path file = SetFile(SetDir(set->id));
  std::optional<toml::table> table;
  if (!set->metadata_damaged) {
    table = ReadToml(file, nullptr);
  }
  if (table) {
    table->insert_or_assign("name", trimmed);
    REX_TRY_VOID(WriteText(file, TomlText(*table)));
  } else {
    SetInfo info = *set;
    info.name = trimmed;
    if (info.source.empty()) {
      info.source = "recovered";
    }
    REX_TRY_VOID(WriteSet(SetDir(set->id), info, {}));
  }
  REXSYS_INFO("save sets: renamed '{}' ({}) to '{}'", old_name, id, trimmed);
  Reload();
  return Ok();
}

Result<void> SaveSetStore::SetPlayerName(std::string_view id, std::string_view name,
                                         bool editable_when_played) {
  const std::string wanted(id);  // id may refer into sets_, which Reload replaces
  Reload();                      // the lock is decided on the files as they are now
  const SetInfo* set = Find(wanted);
  if (!set || set->id != wanted) {
    return Err(ErrorCategory::kConfig, "that save set is gone");
  }
  if (std::string why = PlayerNameRefusal(*set, editable_when_played); !why.empty()) {
    return Err(ErrorCategory::kConfig, std::move(why));
  }
  if (std::string why = CheckPlayerName(name); !why.empty()) {
    return Err(ErrorCategory::kConfig, std::move(why));
  }
  const std::filesystem::path file = SetFile(SetDir(wanted));
  std::optional<toml::table> table = ReadToml(file, nullptr);
  if (!table) {
    return Err(ErrorCategory::kConfig, std::string(kPlayerNameDamaged));
  }
  const std::string trimmed = TrimName(name);
  if (set->played) {
    // Changed with the title setting on: the lock must not go with the missing keys that gave it
    // (a copy made before copies carried the name).
    table->insert_or_assign("used", true);
  }
  table->insert_or_assign("player_name", trimmed);
  REX_TRY_VOID(WriteText(file, TomlText(*table)));
  REXSYS_INFO("save sets: player name of '{}' ({}) set to '{}'", set->name, wanted, trimmed);
  Reload();
  return Ok();
}

Result<void> SaveSetStore::Delete(std::string_view id, std::string_view picked) {
  const SetInfo* set = Find(id);
  if (!set || set->id != id) {
    return Err(ErrorCategory::kConfig, "that save set is gone");
  }
  if (set->active || id == picked) {
    return Err(ErrorCategory::kConfig,
               "This save set is in use. Choose another set for this start first.");
  }
  const std::filesystem::path deleted_root = root_ / kBackupsDir / kDeletedSetsDir;
  std::filesystem::path to = deleted_root / std::format("{}-{}", StampNow(), id);
  for (int i = 2; Exists(to); ++i) {
    to = deleted_root / std::format("{}-{}-{}", StampNow(), i, id);
  }
  REX_TRY_VOID(MoveEntry(SetDir(id), to));
  REXSYS_INFO("save sets: deleted '{}' ({}); kept in '{}'", set->name, id,
              rex::string::PathToUTF8(to));
  PruneStamped(deleted_root, kDeletedSetsKept, to);
  Reload();
  return Ok();
}

void SaveSetStore::KeepLock() {
  const SetInfo* set = Find(active_);
  if (!set || set->metadata_damaged || set->used || !set->last_played.empty() ||
      !ReadPlayed(*set)) {
    return;
  }
  const std::filesystem::path file = SetFile(SetDir(active_));
  std::optional<toml::table> table = ReadToml(file, nullptr);
  if (!table) {
    return;
  }
  table->insert_or_assign("used", true);
  if (auto written = WriteText(file, TomlText(*table)); !written) {
    REXSYS_WARN(
        "save sets: '{}' cannot be marked as played, {}; once parked its player name may be "
        "changed",
        set->name, written.error().GetDescription());
    return;
  }
  FlushFolders({SetDir(active_)});
}

Result<void> SaveSetStore::Switch(std::string_view id) {
  if (id == active_ && choice_reason_.empty()) {
    return Ok();
  }
  const SetInfo* target = Find(id);
  if (!target || target->id != id) {
    return Err(ErrorCategory::kConfig, std::format("there is no save set '{}'", id));
  }
  if (IsCentral()) {
    // Every set stays where it is: only which one is played changes.
    const std::string wanted = target->id;
    const std::string name = target->name;
    if (choice_reason_.empty()) {
      KeepLock();  // else the active set is only offered, and may never have been played here
    }
    REX_TRY_VOID(WriteStore(wanted));
    choice_reason_.clear();
    REXSYS_INFO("save sets: switched {} -> {} ('{}')", active_, wanted, name);
    active_ = wanted;
    Reload();
    return Ok();
  }
  // Parking must not meet older copies of the live files: which one is right is not known here.
  if (const std::vector<std::string> left = ListSetPaths(SetDir(active_) / kDataDir);
      !left.empty()) {
    return Err(ErrorCategory::kConfig,
               std::format("the active save set '{}' still has parked files in '{}' ({}). Move "
                           "them out of that folder (keep the ones you want live in '{}'), then "
                           "switch again",
                           active_, rex::string::PathToUTF8(SetDir(active_) / kDataDir),
                           left.front(), rex::string::PathToUTF8(root_)));
  }
  KeepLock();
  Journal journal;
  journal.from = active_;
  journal.to = std::string(id);
  journal.park_names = ListSetPaths(root_);
  for (const std::string& name : ListNames(SetDir(id) / kDataDir)) {
    if (IsSetPathName(name)) {
      journal.unpark_names.push_back(name);
    }
  }
  g_steps.store(0);
  REX_TRY_VOID(Step("the journal"));
  REX_TRY_VOID(WriteText(SavesDir() / kSwitchFile, JournalText(journal)));
  // The journal is on disk before the first move: file systems that keep no order of metadata
  // changes (exFAT, FAT) could otherwise keep a move and lose the journal that explains it.
  FlushFolders({SavesDir()});
  if (auto ran = RunJournal(root_, journal, true); !ran) {
    REXSYS_WARN(
        "save sets: the switch from '{}' to '{}' stopped, {}; it is finished at the next "
        "start",
        journal.from, journal.to, ran.error().GetDescription());
    return ran;
  }
  REXSYS_INFO("save sets: switched {} -> {} ('{}')", journal.from, journal.to, target->name);
  active_ = journal.to;
  Reload();
  return Ok();
}

std::string ReadActivePlayerName(const std::filesystem::path& user_root) {
  const std::string fallback(kDefaultPlayerName);
  // With a switch cut off, which set's saves are live is not known.
  if (user_root.empty() || SaveSetStore::HasPendingSwitch(user_root)) {
    return fallback;
  }
  const std::filesystem::path saves = SavesDirOf(user_root);
  const std::optional<toml::table> store = ReadToml(saves / kStoreFile, nullptr);
  if (!store) {
    return fallback;
  }
  const std::string active = (*store)["active"].value_or<std::string>("");
  if (!IsSetId(active)) {
    return fallback;
  }
  // A set with no name is damaged for the menu, but its player name still reads, and is the one
  // its saves were played under. A file that is missing or not TOML gives none.
  const std::optional<SetInfo> info = ReadSet(saves / active, active, true);
  return info ? PlayerNameOf(*info) : fallback;
}

namespace {

// "~/" at the start of a path as the home folder; empty when there is none.
std::filesystem::path ExpandHome(const std::filesystem::path& path) {
  if (path.empty() || *path.begin() != "~") {
    return path;
  }
  const std::filesystem::path home = platform::GetHomeFolder();
  return home.empty() ? home : home / path.lexically_relative("~");
}

// The first line of a file, of at most `limit` bytes; empty when the file cannot be read.
std::optional<std::string> ReadFirstLine(const std::filesystem::path& path, size_t limit) {
  // A regular file only: a pipe would hold up the start.
  std::error_code ec;
  std::ifstream stream;
  if (std::filesystem::is_regular_file(path, ec)) {
    stream.open(path, std::ios::binary);
  }
  if (!stream.is_open()) {
    return std::nullopt;
  }
  std::string text(limit, '\0');
  stream.read(text.data(), static_cast<std::streamsize>(text.size()));
  text.resize(static_cast<size_t>(stream.gcount()));
  if (text.starts_with("\xEF\xBB\xBF")) {
    text.erase(0, 3);
  }
  text.resize(std::min(text.find_first_of("\r\n"), text.size()));
  return text;
}

}  // namespace

Result<std::filesystem::path> ResolveCentralFolder(const std::filesystem::path& root,
                                                   const std::filesystem::path& root_file,
                                                   std::string_view game_name) {
  using Path = std::filesystem::path;
  Path folder = root;
  std::string from = "saves.root";
  if (folder.empty()) {
    const Path file = ExpandHome(root_file);
    if (file.empty() || !Exists(file)) {
      return Path();
    }
    from = rex::string::PathToUTF8(file);
    const std::optional<std::string> line = ReadFirstLine(file, 4096);
    if (!line) {
      return Err<Path>(ErrorCategory::kConfig, std::format("'{}' cannot be read", from));
    }
    folder = rex::string::to_path(TrimName(*line));
    if (folder.empty()) {
      return Path();
    }
  }
  folder = ExpandHome(folder);
  if (!folder.is_absolute()) {
    return Err<Path>(ErrorCategory::kConfig, std::format("the folder '{}' in {} is not a full path",
                                                         rex::string::PathToUTF8(folder), from));
  }
  folder = folder.lexically_normal();
  if (!folder.has_filename()) {
    folder = folder.parent_path();
  }
  if (!IsDirectory(folder) && !IsDirectory(folder.parent_path())) {
    return Err<Path>(
        ErrorCategory::kIO,
        std::format("neither the folder '{}' in {} nor the one above it is there; is its drive "
                    "connected?",
                    rex::string::PathToUTF8(folder), from));
  }
  return folder / rex::string::to_path(platform::SanitizeFolderName(game_name, "game"));
}

std::string ReadDefaultPlayerName(const std::filesystem::path& file) {
  const std::filesystem::path path = ExpandHome(file);
  if (path.empty() || !Exists(path)) {
    return {};
  }
  const std::optional<std::string> line = ReadFirstLine(path, 256);
  if (!line) {
    REXSYS_WARN("player name: '{}' cannot be read; the default name is not used",
                rex::string::PathToUTF8(path));
    return {};
  }
  const std::string& text = *line;
  if (std::string why = CheckPlayerName(text); !why.empty()) {
    REXSYS_WARN("player name: the first line of '{}' is not used as the default name. {}",
                rex::string::PathToUTF8(path), why);
    return {};
  }
  return TrimName(text);
}

bool IsInUse(const Error& error) {
  return platform::InstanceLock::IsHeldElsewhere(error);
}

Result<void> ApplyChoice(SaveSetStore& store, std::string_view wanted) {
  if (store.IsCentral()) {
    store.Reload();  // another machine's changes may have arrived since it was opened
  }
  std::string id = store.GetActiveId();
  if (!wanted.empty()) {
    const SetInfo* set = store.Find(wanted);
    if (set && set->id != wanted && store.LabelOf(*set) != set->name) {
      return Err(ErrorCategory::kConfig,
                 std::format("several save sets are named '{}'; name one by its folder, such as "
                             "'{}'",
                             wanted, set->id));
    }
    if (!set) {
      return Err(ErrorCategory::kConfig, std::format("there is no save set '{}'", wanted));
    }
    id = set->id;
  }
  if (store.IsCentral()) {
    // Started all the same, the game would make a new save there, or play this one as "User".
    const SetInfo* set = store.Find(id);
    if (!set || set->id != id) {
      return Err(ErrorCategory::kIO, std::format("the folder of the save set '{}' is gone", id));
    }
    if (set->metadata_damaged) {
      return Err(ErrorCategory::kFormat,
                 std::format("'{}' of the save set '{}' is missing or cannot be read. If the "
                             "folder is still being synchronised, wait for it. Else rename the set in "
                             "Game management of the launch menu, which writes the file again, "
                             "with the player name User",
                             kProfileFile, set->name));
    }
  }
  if (id != store.GetActiveId() || !store.GetChoiceReason().empty()) {
    if (auto switched = store.Switch(id); !switched) {
      // A switch stopped part way is finished from its journal, as the next start would; one
      // that stopped before its journal left everything where it was.
      if (auto finished = store.FinishPending(); !finished) {
        return Err(finished.error());
      }
      if (store.GetActiveId() != id) {
        return Err(switched.error());
      }
    }
  }
  store.MarkPlayed(id);
  return Ok();
}

Result<bool> SaveSetStore::FinishPending() {
  if (IsCentral()) {
    Reload();
    return false;
  }
  REX_TRY(const bool finished, FinishLocked(root_));
  REX_TRY_VOID(Repair());
  return finished;
}

void SaveSetStore::MarkPlayed(std::string_view id) {
  const std::string wanted(id);  // id may refer into sets_, which Reload replaces
  Reload();                      // whether it was played is decided on the files as they are now
  const SetInfo* set = Find(wanted);
  if (!set || set->id != wanted || set->metadata_damaged) {
    return;
  }
  const std::filesystem::path file = SetFile(SetDir(wanted));
  std::optional<toml::table> table = ReadToml(file, nullptr);
  if (!table) {
    return;
  }
  table->insert_or_assign("last_played", NowText());
  if (!set->pending_player_name.empty()) {
    // In the same write: a set is never played under a name it does not hold.
    table->insert_or_assign("player_name", set->pending_player_name);
  }
  if (auto written = WriteText(file, TomlText(*table)); !written) {
    REXSYS_WARN("save sets: '{}' not updated, {}", rex::string::PathToUTF8(file),
                written.error().GetDescription());
  }
  Reload();
}

Result<ImportIntoSetsResult> SaveSetStore::ImportIntoNewSets(filesystem::IFileSystemFactory& files,
                                                             const std::filesystem::path& folder,
                                                             u32 title_id, std::string_view name,
                                                             std::string_view player_name) {
  const WaitingImports waiting = ListWaitingImports(files, folder, title_id);
  if (waiting.packages.empty()) {
    return Err<ImportIntoSetsResult>(ErrorCategory::kConfig,
                                     "No saves of this game wait to be imported.");
  }
  std::vector<u64> profiles;
  for (const WaitingPackage& package : waiting.packages) {
    if (std::ranges::find(profiles, package.profile_id) == profiles.end()) {
      profiles.push_back(package.profile_id);
    }
  }
  if (sets_.size() + profiles.size() > kMaxSets) {
    return Err<ImportIntoSetsResult>(
        ErrorCategory::kConfig,
        std::format("A game can have {} save sets; this import needs {} more. Delete some first.",
                    kMaxSets, profiles.size()));
  }
  if (std::string why = CheckName(name); !why.empty()) {
    return Err<ImportIntoSetsResult>(ErrorCategory::kConfig, std::move(why));
  }
  if (std::string why = CheckPlayerName(player_name); !why.empty()) {
    return Err<ImportIntoSetsResult>(ErrorCategory::kConfig, std::move(why));
  }
  ImportIntoSetsResult result;
  std::vector<std::string> names;
  for (const u64 profile : profiles) {
    const std::string set_name = UniqueName(name);
    const std::string id = NewId(set_name);
    const std::filesystem::path tmp = SavesDir() / (std::string(kTmpPrefix) + id);
    const rex::ScopeGuard remove_tmp([&tmp] {
      std::error_code removed;
      std::filesystem::remove_all(tmp, removed);
    });
    std::error_code ec;
    std::filesystem::create_directories(NewFilesDir(tmp), ec);
    SaveTree tree{
        .root = NewFilesDir(tmp), .backups = root_ / kBackupsDir, .xuid = xam::kSignedInXuid};
    if (IsCentral()) {
      tree.staging = tmp / kStagingDirName;
    }
    bool changed = false;
    // The packages stay in the drop folder until the set is in place: a set that cannot be
    // written, or a crash before it is, leaves them there to import again.
    const auto entries = ImportSavePackages(
        files, folder, false, title_id, tree, {},
        [profile](const xam::PackageInfo& info) { return info.profile_id == profile; }, &changed);
    size_t imported = 0;
    toml::array packages;
    for (const xam::SaveImportEntry& entry : entries) {
      if (entry.outcome == xam::SaveImportEntry::Outcome::kImported) {
        ++imported;
        packages.push_back(rex::string::PathToUTF8(entry.path.filename()));
      } else if (entry.outcome == xam::SaveImportEntry::Outcome::kFailed) {
        ++result.failed;
      }
    }
    if (imported == 0) {
      continue;
    }
    SetInfo info = NewSetInfo(id, set_name, "console-import", "Xbox 360 import");
    info.player_name = TrimName(player_name);
    toml::table extra;
    extra.insert("packages", std::move(packages));
    extra.insert("profile_id", std::format("{:016X}", profile));
    extra.insert("title_id", std::format("{:08X}", title_id));
    REX_TRY_VOID(Step("the imported set's details"));
    REX_TRY_VOID(WriteSet(tmp, info, TomlText(extra)));
    FlushTree(tmp);
    REX_TRY_VOID(MoveEntry(tmp, SetDir(id)));
    FlushFolders({SavesDir()});
    ConsumeImported(folder, title_id, entries);
    REXSYS_INFO("save sets: imported {} save(s) of profile {:016X} into '{}' ({})", imported,
                profile, set_name, id);
    result.imported += imported;
    result.set_ids.push_back(id);
    names.push_back(set_name);
    Reload();
  }
  if (result.set_ids.empty()) {
    result.message = "No save could be imported. See the log.";
  } else {
    std::string list;
    for (const std::string& set_name : names) {
      list += std::format("{}'{}'", list.empty() ? "" : " and ", set_name);
    }
    result.message = std::format("{} save{} imported into {}.", result.imported,
                                 result.imported == 1 ? "" : "s", list);
    if (result.failed > 0) {
      result.message += std::format(" {} could not be imported.", result.failed);
    }
  }
  return result;
}

Result<ImportIntoSetsResult> SaveSetStore::ImportIntoActive(filesystem::IFileSystemFactory& files,
                                                            const std::filesystem::path& folder,
                                                            u32 title_id) {
  Reload();
  SaveTree tree{.root = GetLiveRoot(), .backups = root_ / kBackupsDir, .xuid = xam::kSignedInXuid};
  if (IsCentral()) {
    tree.staging = tree.root / kStagingDirName;
  }
  if (const SetInfo* before = Find(active_); before && !before->pending_player_name.empty()) {
    // An empty set that waits for the default name takes it now, before there are files in it: with
    // files and no name it would count as played under User.
    const std::filesystem::path file = SetFile(SetDir(active_));
    Result<void> written = Err(ErrorCategory::kIO, "it cannot be read");
    if (std::optional<toml::table> table = ReadToml(file, nullptr)) {
      table->insert_or_assign("player_name", before->pending_player_name);
      written = WriteText(file, TomlText(*table));
    }
    if (!written) {
      REXSYS_WARN("save sets: no player name in '{}', {}; the import runs as {}",
                  rex::string::PathToUTF8(file), written.error().GetDescription(),
                  kDefaultPlayerName);
    }
  }
  ImportIntoSetsResult result;
  for (const xam::SaveImportEntry& entry :
       ImportSavePackages(files, folder, true, title_id, tree, {}, {}, nullptr)) {
    if (entry.outcome == xam::SaveImportEntry::Outcome::kImported) {
      ++result.imported;
    } else if (entry.outcome == xam::SaveImportEntry::Outcome::kFailed) {
      ++result.failed;
    }
  }
  Reload();
  const SetInfo* active = Find(active_);
  const std::string name = active ? active->name : active_;
  result.set_ids.push_back(active_);
  result.message = result.imported == 0
                       ? std::string("No save could be imported. See the log.")
                       : std::format("{} save{} imported into '{}'. Replaced saves are backed up.",
                                     result.imported, result.imported == 1 ? "" : "s", name);
  if (result.imported > 0 && result.failed > 0) {
    result.message += std::format(" {} could not be imported.", result.failed);
  }
  REXSYS_INFO("save sets: imported {} save(s) into the active set '{}' ({})", result.imported, name,
              active_);
  return result;
}

}  // namespace rex::saves
