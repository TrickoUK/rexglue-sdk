/**
 * @file        install/install.h
 * @brief       First-run install: find the player's copy of a title among loose or zipped packages,
 *              check it is the version the program was built from, and unpack it.
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/filesystem/file_system_factory.h>
#include <rex/filesystem/stfs.h>
#include <rex/result.h>
#include <rex/types.h>

namespace rex::install {

/** What a package is, from the content type in its header. */
enum class PackageKind { kGame, kTitleUpdate, kAddon };

/** One package found by Scan. Identity comes from the header only, never from file or folder names. */
struct Package {
  PackageKind kind = PackageKind::kGame;
  u32 title_id = 0;
  u32 media_id = 0;
  u32 version = 0;
  std::string content_id;  ///< 40 hex digits.
  std::string name;        ///< Display name, UTF-8.
  std::filesystem::path path;  ///< The package file, or the zip that holds it.
  std::string zip_entry;       ///< Entry name when inside a zip, else empty.
  u64 size = 0;                ///< Bytes of the package, data files included.
};

struct ScanResult {
  std::vector<Package> packages;
  std::vector<std::string> notes;  ///< Files that could not be read, for the player.
};

/**
 * Looks for packages under the given folders (or files), looking inside zips. Folders deeper than
 * max_depth, and symlinked folders, are not entered.
 */
[[nodiscard]] ScanResult Scan(std::span<const std::filesystem::path> roots, int max_depth = 6);

/** A file a package must hold, with its expected contents. */
struct FileCheck {
  std::string path;    ///< Path inside the package, '/' separated.
  std::string sha256;  ///< 64 hex digits.
};

/** What one title needs. */
struct Spec {
  u32 title_id = 0;
  std::vector<u32> media_ids;          ///< Accepted game media ids; empty accepts any.
  std::vector<FileCheck> game_checks;  ///< At least the executable.
  /** Files the title update must hold. Empty: the title takes no update. */
  std::vector<FileCheck> update_checks;
  std::string update_dir = "update";  ///< Where the update unpacks: "update", or "game" to overlay.
};

/** The packages of a scan that belong to a title. */
struct Selection {
  std::vector<Package> games;    ///< Candidates, tried in order.
  std::vector<Package> updates;  ///< Candidates, tried in order.
  std::vector<Package> addons;   ///< All of them, one per content id.
};

[[nodiscard]] Selection Select(const Spec& spec, const ScanResult& scan);

/**
 * Bytes unpacked so far, the expected total and the package being unpacked. Returning false stops
 * the install; it starts again the next time.
 */
using Progress = std::function<bool(u64 done, u64 total, std::string_view what)>;

struct InstallReport {
  bool installed_game = false;
  std::vector<std::string> installed_addons;  ///< Display names.
  std::vector<std::string> notes;
};

/**
 * Installs into dest: dest/game, dest/update and dest/addons, then a marker file. A title already
 * installed only gains the add-ons it lacks. The sources are not changed. Work happens in
 * dest/.installing and is renamed into place, so an interrupted install starts again.
 *
 * @return An error whose message says what is missing or wrong.
 */
[[nodiscard]] Result<InstallReport> Install(const Spec& spec, const Selection& selection,
                                            rex::filesystem::IFileSystemFactory& factory,
                                            const std::filesystem::path& dest,
                                            const Progress& progress = {});

/** Whether dest holds a finished install made for this spec. */
[[nodiscard]] bool IsInstalled(const Spec& spec, const std::filesystem::path& dest);

}  // namespace rex::install
