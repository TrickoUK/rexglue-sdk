/**
 * @file        xam/save_sets.h
 * @brief       Named save sets of a user folder (SAVE-MANAGEMENT-PLAN.md): the active set stays
 *              where saves always were, the others are parked under saves/<id>/data/. With a
 *              central folder (saves.root) every set is a folder <root>/<game>/<id>/ instead,
 *              played in place, and only which one is active is kept in the user folder
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <rex/filesystem/stfs.h>
#include <rex/platform/process.h>
#include <rex/result.h>
#include <rex/types.h>
#include <rex/utility.h>
#include <rex/xam/content_manager.h>

namespace rex::filesystem {
class IFileSystemFactory;
}  // namespace rex::filesystem

namespace rex::saves {

inline constexpr std::string_view kSavesDirName = "saves";
/** Holds a save being imported into a central set; removed when the import is done. */
inline constexpr std::string_view kStagingDirName = ".tmp-staging";
inline constexpr std::string_view kMainSetId = "main";
inline constexpr std::string_view kMainSetName = "Main save";
inline constexpr size_t kMaxSets = 20;
inline constexpr size_t kMaxNameLength = 32; /**< In characters (code points). */
inline constexpr size_t kDeletedSetsKept = 5;
/** The player name (gamertag) a title sees when a set names none (PLAYER-NAME-PLAN.md). */
inline constexpr std::string_view kDefaultPlayerName = "User";
/** What XUserGetName's 16 byte buffer holds with its terminator. */
inline constexpr size_t kMaxPlayerNameLength = 15;
/** Why the player name of a set already played cannot be changed. */
inline constexpr std::string_view kPlayerNameLocked =
    "Locked: this save has been played. This game has not been tested with a changed name.";
/** Why the player name of a set with unreadable details cannot be changed. */
inline constexpr std::string_view kPlayerNameDamaged = "Rename this save set first";

/**
 * True for an entry name at the user root that belongs to a save set: a profile folder (16 hex
 * digits, not the shared all-zero one that holds add-ons) or a title folder (8 hex digits, the
 * title-specific profile settings). The one definition of what a set holds.
 */
bool IsSetPathName(std::string_view name);

/** The set paths (folders only) under a root, sorted. */
std::vector<std::string> ListSetPaths(const std::filesystem::path& root);

/** A name with the spaces at both ends removed. */
std::string TrimName(std::string_view name);

/** Counts the characters (UTF-8 code points) of a text. */
size_t CountCharacters(std::string_view text);

/**
 * Checks a player name: 1 to kMaxPlayerNameLength ASCII letters, digits and spaces after trimming
 * (game fonts may lack symbols). Sets may share one.
 *
 * @return Empty when it may be used, else why not.
 */
std::string CheckPlayerName(std::string_view name);

/** One save set, as the menu lists it. */
struct SetInfo {
  std::string id; /**< Its folder's name, kept over a rename. */
  std::string name;
  std::string source;      /**< existing, new, copy, console-import, recovered. */
  std::string source_note; /**< "copy of Main save", "Xbox 360 import". */
  std::string created;     /**< "2026-12-18 15:30:12", local time; may be empty. */
  std::string last_played; /**< Empty when never played. */
  std::string player_name; /**< set.toml player_name; empty when missing or invalid. */
  /** The default name the set takes when first played; empty when it has a name, was played or
   * holds files. */
  std::string pending_player_name;
  bool used = false;       /**< set.toml used: a copy of a set already played. */
  bool played = false;     /**< Has been played, or may have been: the player name is locked. */
  bool active = false;
  bool metadata_damaged = false; /**< set.toml unreadable or missing. */
  bool data_missing = false;     /**< A parked set without data/: listed as empty. */
};

/** The player name a title sees on this set. */
std::string PlayerNameOf(const SetInfo& info);

/**
 * Why the player name of a set cannot be changed, empty when it can.
 *
 * @param editable_when_played The title was tested with a changed name
 * (saves.player_name_editable): lifts the lock of a played set, never of a damaged one.
 */
std::string PlayerNameRefusal(const SetInfo& info, bool editable_when_played);

/**
 * The player name of the active set of a user folder, for the title about to start. Reads only,
 * with or without the store; kDefaultPlayerName on any problem.
 */
std::string ReadActivePlayerName(const std::filesystem::path& user_root);

/**
 * The default player name in a file (saves.default_player_name_file): its first line, trimmed.
 *
 * @param file The file; "~/" at its start is the home folder.
 * @return Empty when there is no such file, or (logged) when it holds no usable name.
 */
std::string ReadDefaultPlayerName(const std::filesystem::path& file);

/**
 * This game's folder for its save sets under the central folder of every game (saves.root).
 *
 * @param root The central folder; empty: the first line of root_file.
 * @param root_file A text file; "~/" at its start is the home folder. Missing or empty: none.
 * @param game_name The game's folder name, made safe for every host.
 * @return The folder, not created here; empty when no central folder is set. An error when one is
 * set and cannot be used: a relative path, an unreadable file, or no folder above it to create it
 * in (a drive that is not mounted).
 */
Result<std::filesystem::path> ResolveCentralFolder(const std::filesystem::path& root,
                                                   const std::filesystem::path& root_file,
                                                   std::string_view game_name);

/** Test hooks: a stop after a number of steps of an operation, as a crash would leave it. */
namespace testing {
/** Fails the operation before step `steps` (0 = before the first). Negative turns it off. */
void SetFaultAfterSteps(i32 steps);
/** The steps taken by the last switch, to size a fault sweep. */
i32 GetStepsTaken();
}  // namespace testing

/** A console save package waiting in the drop folder, for the page's import list. */
struct WaitingPackage {
  std::filesystem::path path;
  std::string display_name;
  u64 size = 0;
  u64 profile_id = 0;
};

/** What waits in the drop folder for a title. */
struct WaitingImports {
  std::vector<WaitingPackage> packages; /**< This title's saves, one per save name. */
  size_t ignored = 0;                   /**< Other titles, profiles, add-ons: skipped, left. */
};

/** Lists the saves of a title waiting in a drop folder (done/ not searched). Reads headers only. */
WaitingImports ListWaitingImports(filesystem::IFileSystemFactory& files,
                                  const std::filesystem::path& folder, u32 title_id);

/** Where an import writes: a tree laid out as the user folder is. */
struct SaveTree {
  std::filesystem::path root;    /**< <root>/<XUID>/<TID>/00000001/<name>/ and its header. */
  std::filesystem::path backups; /**< backups/: <TID>/<time>/ for replaced saves, staging/. */
  u64 xuid = 0;
  /** Where packages are extracted, on the file system of root; empty: backups/staging. */
  std::filesystem::path staging = {};  // NOLINT(readability-redundant-member-init)
};

/** Lets the content manager hold a save while it is replaced; empty in the launch menu. */
struct SaveImportHooks {
  /** Called before a save folder is replaced; an error skips the package. */
  std::function<Result<void>(const std::filesystem::path& save_path,
                             const kernel::XCONTENT_AGGREGATE_DATA& data)>
      begin;
  std::function<void(const std::filesystem::path& save_path)> end;
};

/**
 * Imports console save packages into a save tree: the body of ContentManager::ImportSaves, usable
 * before a title loads.
 *
 * @param source A package or a folder of them (done/ skipped).
 * @param consume Moves each package taken into done/<time>/ beside it.
 * @param accept Optional: only packages it accepts are looked at (the others are not listed).
 * @param changed Set true when a save was imported.
 */
std::vector<xam::SaveImportEntry> ImportSavePackages(
    filesystem::IFileSystemFactory& files, const std::filesystem::path& source, bool consume,
    u32 title_id, const SaveTree& tree, const SaveImportHooks& hooks,
    const std::function<bool(const xam::PackageInfo&)>& accept, bool* changed);

/** The package information a header gives. */
xam::PackageInfo BuildPackageInfo(const filesystem::XContentPackageHeader& header);

/** What an import into new sets did. */
struct ImportIntoSetsResult {
  std::vector<std::string> set_ids; /**< One per console profile that had a save imported. */
  size_t imported = 0;
  size_t failed = 0;
  std::string message; /**< "2 saves imported into 'Xbox save 18 Dec 2026'". */
};

/**
 * The save sets of one user folder. Opening takes saves/.lock for the life of the object, so one
 * process at a time changes them.
 */
class SaveSetStore : NonCopyable {
 public:
  ~SaveSetStore();

  /** True when saves/switch.toml says a switch was cut off. Reads only. */
  static bool HasPendingSwitch(const std::filesystem::path& user_root);

  /**
   * Finishes a switch that was cut off (a crash, a kill), the one thing done at a start without
   * the menu. Writes nothing when there is no journal.
   *
   * @return True when a switch was finished.
   */
  static Result<bool> FinishPendingSwitch(const std::filesystem::path& user_root,
                                          f64 lock_wait_seconds = 5.0);

  /**
   * Opens the store: takes the lock, finishes a cut-off switch, removes stale temporary sets,
   * registers the existing folder as "Main save" when there is no store yet, and repairs a
   * damaged one (SAVE-MANAGEMENT-PLAN.md section 6).
   *
   * @param lock_wait_seconds How long to wait for another process's lock.
   * @param default_player_name The name a set without one takes when first played; empty: none.
   * @param central This game's folder in the central folder (ResolveCentralFolder); empty: the
   * sets are in the user folder. The first time, the sets of the user folder are copied into it
   * and left as they are. An error when this game had sets there and there are none now: the
   * folder is not the one it was, and a new save would hide that.
   */
  static Result<std::unique_ptr<SaveSetStore>> Open(const std::filesystem::path& user_root,
                                                    f64 lock_wait_seconds = 0.0,
                                                    std::string_view default_player_name = {},
                                                    const std::filesystem::path& central = {});

  const std::filesystem::path& GetRoot() const { return root_; }
  /** True when the sets are in the central folder. */
  bool IsCentral() const { return !central_.empty(); }
  /** The folder the title reads and writes the active set's saves in. */
  std::filesystem::path GetLiveRoot() const { return IsCentral() ? SetDir(active_) : root_; }

  /** The sets, last played first. */
  const std::vector<SetInfo>& GetSets() const { return sets_; }
  const std::string& GetActiveId() const { return active_; }
  /**
   * Why the player has to choose a set before a start: the central folder has sets, and the one
   * played on this machine is not among them or cannot be read, or none was played. The active one
   * is then only the one offered. Empty when nothing has to be chosen; Switch settles it.
   */
  const std::string& GetChoiceReason() const { return choice_reason_; }
  /** The default player name this store was opened with; empty when there is none. */
  const std::string& GetDefaultPlayerName() const { return default_player_name_; }
  /** A set by id, or by name ignoring case. */
  const SetInfo* Find(std::string_view id_or_name) const;

  /**
   * Checks a name for a set: 1 to kMaxNameLength characters after trimming, printable, unique
   * ignoring case (except_id's own name excepted).
   *
   * @return Empty when it may be used, else why not.
   */
  std::string CheckName(std::string_view name, std::string_view except_id = {}) const;

  /** How a list shows a set: its name, or its folder when another has the same name. */
  std::string LabelOf(const SetInfo& info) const;

  /** base, or base " (2)", " (3)"... the first not taken. */
  std::string UniqueName(std::string_view base) const;

  /** Why no set can be added now (the limit), empty when one can. */
  std::string CheckCanAdd() const;

  /** Bytes of a set's files (the live paths of the active one). */
  u64 GetSize(std::string_view id) const;

  Result<std::string> Create(std::string_view name,
                             std::string_view player_name = kDefaultPlayerName);
  Result<std::string> Duplicate(std::string_view id, std::string_view name);
  Result<void> Rename(std::string_view id, std::string_view name);
  /** Changes a set's player name; refused as PlayerNameRefusal says, on the set read again. */
  Result<void> SetPlayerName(std::string_view id, std::string_view name,
                             bool editable_when_played = false);
  /** Moves a set to backups/deleted-sets/; refused for the active set and for `picked`. */
  Result<void> Delete(std::string_view id, std::string_view picked = {});
  /** Finishes a switch cut off in this process (the lock is held), then reads the sets again. */
  Result<bool> FinishPending();
  /** Makes another set active, under the journal. */
  Result<void> Switch(std::string_view id);
  /** Notes that a set is played at this start; one that waits for the default name takes it. */
  void MarkPlayed(std::string_view id);

  /**
   * Imports this title's waiting saves into new sets, one per console profile, named name (then
   * "name (2)"...), each with player_name. Packages taken move to done/ in the drop folder.
   */
  Result<ImportIntoSetsResult> ImportIntoNewSets(
      filesystem::IFileSystemFactory& files, const std::filesystem::path& folder, u32 title_id,
      std::string_view name, std::string_view player_name = kDefaultPlayerName);

  /** Imports into the active set, replacing saves of the same name (backed up as before). */
  Result<ImportIntoSetsResult> ImportIntoActive(filesystem::IFileSystemFactory& files,
                                                const std::filesystem::path& folder, u32 title_id);

  /** Reads the sets again from disk. */
  void Reload();

 private:
  SaveSetStore(std::filesystem::path root, platform::InstanceLock lock);

  /** Where the sets' folders are: saves/ of the user folder, or the central folder. */
  std::filesystem::path SavesDir() const;
  std::filesystem::path SetDir(std::string_view id) const;
  /** The file with a set's details, in its folder. */
  std::filesystem::path SetFile(const std::filesystem::path& dir) const;
  /** Where the files of a set are: the user root for the active one that is not central. */
  std::filesystem::path FilesDir(const SetInfo& info) const;
  /** Where the files go in the folder of a set being made. */
  std::filesystem::path NewFilesDir(const std::filesystem::path& dir) const;
  /** True when the set holds a file: parked ones, and the live ones of the active set. */
  bool HoldsFiles(const SetInfo& info) const;
  /** IsPlayed over the set's files as they are now. */
  bool ReadPlayed(const SetInfo& info) const;
  /**
   * Writes used on the active set, about to be parked, when it counts as played: some of what says
   * so holds only while it is active. Before the journal, so a crash leaves either set.toml with
   * the set still active. A write that fails is logged and the switch goes on.
   */
  void KeepLock();
  Result<void> Repair();
  /** Opens the sets of the central folder: the first time, copies those of the user folder. */
  Result<void> OpenCentral();
  /** Copies the sets of the user folder into the central one. Sets active_ to the active one's. */
  Result<void> CopyLocalSets(std::string_view origin);
  /** A free id; that of a central set starts with its first name, for a person who looks there. */
  std::string NewId(std::string_view name = {}) const;
  Result<void> WriteSet(const std::filesystem::path& dir, const SetInfo& info,
                        const std::string& extra) const;
  Result<void> WriteStore(std::string_view active) const;

  std::filesystem::path root_;
  std::filesystem::path central_; /**< Empty: the sets are in root_. */
  platform::InstanceLock lock_;
  std::vector<SetInfo> sets_;
  std::string active_;
  std::string choice_reason_;
  std::string default_player_name_;
};

/**
 * Makes the set `wanted` names (its id or its name; empty: the active one) active for this start
 * and marks it played. An error when that set is not active afterwards (no such set, a switch
 * that could not be made or finished): the game must not start on other saves than the ones
 * asked for.
 */
Result<void> ApplyChoice(SaveSetStore& store, std::string_view wanted);

/** Reports whether an Open error means another process holds the save sets' lock, rather than a
 * folder or lock file that cannot be used at all (no permission, a read-only disk). */
bool IsInUse(const Error& error);

}  // namespace rex::saves
