/**
 * @file        install/install.cpp
 *
 * @copyright   Copyright (c) 2026
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/install/install.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <set>

#include <excrypt.h>

#include <rex/filesystem/stfs.h>
#include <rex/platform.h>

#if REX_PLATFORM_LINUX
#include <fcntl.h>
#include <unistd.h>
#endif

#include "install/zip_reader.h"

namespace rex::install {

namespace {

namespace fs = rex::filesystem;
namespace stdfs = std::filesystem;

constexpr size_t kChunk = size_t{4} << 20;
constexpr size_t kHeaderSize = sizeof(fs::XContentPackageHeader);
constexpr std::string_view kWork = ".installing";
constexpr std::string_view kMarker = "install.txt";
/** Failures of one add-on source before it is left alone: a drive may fail once. */
constexpr std::ptrdiff_t kTries = 3;
constexpr std::string_view kSystemUpdate = "$SystemUpdate";
/** Add-ons whose source could not be read, a line per failure. */
constexpr std::string_view kFailed = "failed-addons.txt";
/** The marker of an install that is moving its folders into place. */
constexpr std::string_view kUnfinished = "rexinstall 1 unfinished\n";

/** Writes everything buffered for the folder's filesystem, so a power cut keeps what follows. */
Result<void> Sync(const stdfs::path& folder) {
#if REX_PLATFORM_LINUX
  const int descriptor = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  const bool synced = descriptor >= 0 && ::syncfs(descriptor) == 0;
  if (descriptor >= 0) {
    ::close(descriptor);
  }
  if (!synced) {
    return std::unexpected(Error(ErrorCategory::kValidation,
                                 std::format("cannot write '{}' to disk", folder.string())));
  }
#endif
  return Ok();
}

std::unexpected<Error> Fail(std::string message) {
  return std::unexpected(Error(ErrorCategory::kValidation, std::move(message)));
}

bool IsPackageMagic(std::span<const u8> bytes) {
  return bytes.size() >= 4 && (!std::memcmp(bytes.data(), "LIVE", 4) ||
                               !std::memcmp(bytes.data(), "PIRS", 4) ||
                               !std::memcmp(bytes.data(), "CON ", 4));
}

std::string Hex(std::span<const u8> bytes) {
  std::string text;
  for (u8 byte : bytes) {
    text += std::format("{:02X}", byte);
  }
  return text;
}

std::string Utf8(const rex::be_u16* units, size_t count) {
  std::string text;
  for (size_t i = 0; i < count; ++i) {
    const u16 unit = units[i];
    if (unit == 0) {
      break;
    }
    if (unit < 0x80) {
      text += static_cast<char>(unit);
    } else if (unit < 0x800) {
      text += static_cast<char>(0xC0 | (unit >> 6));
      text += static_cast<char>(0x80 | (unit & 0x3F));
    } else if (unit < 0xD800 || unit > 0xDFFF) {
      text += static_cast<char>(0xE0 | (unit >> 12));
      text += static_cast<char>(0x80 | ((unit >> 6) & 0x3F));
      text += static_cast<char>(0x80 | (unit & 0x3F));
    }
  }
  return text;
}

/** The package a header describes, or nothing for a content type the installer has no use for. */
std::optional<Package> Describe(std::span<const u8> bytes) {
  if (bytes.size() < kHeaderSize || !IsPackageMagic(bytes)) {
    return std::nullopt;
  }
  auto header = std::make_unique<fs::XContentPackageHeader>();
  std::memcpy(static_cast<void*>(header.get()), bytes.data(), kHeaderSize);
  Package package;
  switch (static_cast<u32>(header->metadata.content_type.Get())) {
    case 0x00004000:  // installed game
    case 0x00007000:  // Games on Demand
    case 0x000D0000:  // Arcade title
      package.kind = PackageKind::kGame;
      break;
    case 0x000B0000:
      package.kind = PackageKind::kTitleUpdate;
      break;
    case 0x00000002:
      package.kind = PackageKind::kAddon;
      break;
    default:
      return std::nullopt;
  }
  const auto& info = header->metadata.execution_info;
  package.title_id = info.title_id;
  package.media_id = info.media_id;
  package.version = info.version_value;
  package.content_id = Hex(header->header.content_id);
  package.name = Utf8(header->metadata.display_name_raw.uint[0], 128);
  return package;
}

void ScanZip(const stdfs::path& zip, ScanResult& result) {
  auto entries = ListZip(zip);
  if (!entries) {
    result.notes.push_back(entries.error().message);
    return;
  }
  for (const ZipEntry& entry : *entries) {
    if (entry.name.find(".data/") != std::string::npos || entry.size < kHeaderSize) {
      continue;
    }
    std::vector<u8> head;
    auto read = ReadZipEntry(zip, entry, [&](std::span<const u8> piece) {
      const size_t take = std::min(piece.size(), kHeaderSize - head.size());
      head.insert(head.end(), piece.begin(), piece.begin() + static_cast<std::ptrdiff_t>(take));
      return head.size() < kHeaderSize && (head.size() < 4 || IsPackageMagic(head));
    });
    if (!read) {
      result.notes.push_back(read.error().message);
      continue;
    }
    auto package = Describe(head);
    if (!package) {
      continue;
    }
    package->path = zip;
    package->zip_entry = entry.name;
    package->size = entry.size;
    const std::string data = entry.name + ".data/";
    for (const ZipEntry& other : *entries) {
      if (other.name.starts_with(data)) {
        package->size += other.size;
      }
    }
    result.packages.push_back(std::move(*package));
  }
}

void ScanFile(const stdfs::path& path, ScanResult& result) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    result.notes.push_back(std::format("'{}': cannot open", path.string()));
    return;
  }
  std::vector<u8> head(kHeaderSize);
  stream.read(reinterpret_cast<char*>(head.data()), static_cast<std::streamsize>(head.size()));
  head.resize(static_cast<size_t>(stream.gcount()));
  if (head.size() >= 4 && !std::memcmp(head.data(), "PK\3\4", 4)) {
    ScanZip(path, result);
    return;
  }
  if (head.size() >= 4 &&
      (!std::memcmp(head.data(), "Rar!", 4) || !std::memcmp(head.data(), "7z\xBC\xAF", 4))) {
    result.notes.push_back(
        std::format("'{}': this archive type is not read, unpack it first", path.string()));
    return;
  }
  auto package = Describe(head);
  if (!package) {
    return;
  }
  package->path = path;
  std::error_code ec;
  package->size = stdfs::file_size(path, ec);
  const stdfs::path data = path.string() + ".data";
  for (stdfs::directory_iterator it(data, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code size_ec;
    const auto size = it->file_size(size_ec);
    if (!size_ec) {
      package->size += size;
    }
  }
  result.packages.push_back(std::move(*package));
}

void ScanPath(const stdfs::path& path, int depth, ScanResult& result) {
  std::error_code ec;
  if (stdfs::is_regular_file(path, ec)) {
    ScanFile(path, result);
    return;
  }
  if (!stdfs::is_directory(path, ec)) {
    return;
  }
  std::vector<stdfs::path> children;
  for (stdfs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
    children.push_back(it->path());
  }
  if (ec) {
    result.notes.push_back(std::format("'{}': cannot be listed", path.string()));
  }
  std::ranges::sort(children);
  for (const stdfs::path& child : children) {
    std::error_code child_ec;
    if (stdfs::is_directory(child, child_ec)) {
      // A package's data folder holds only its data files.
      if (depth > 0 && !stdfs::is_symlink(child, child_ec) && child.extension() != ".data") {
        ScanPath(child, depth - 1, result);
      }
    } else if (stdfs::is_regular_file(child, child_ec)) {
      ScanFile(child, result);
    }
  }
}

bool IsSafeName(std::string_view name) {
  return !name.empty() && name != "." && name != ".." &&
         name.find_first_of(std::string_view("/\\\0", 3)) == std::string_view::npos;
}

struct Meter {
  const Progress& progress;
  u64 total = 0;
  u64 done = 0;
  std::string what{};
  bool stopped = false;
  /** Returns false once the caller asked to stop. */
  bool Add(u64 bytes) {
    done += bytes;
    if (progress && !stopped) {
      stopped = !progress(std::min(done, total), total, what);
    }
    return !stopped;
  }
};

constexpr std::string_view kStopped = "The install was stopped.";

Result<void> WriteZipFile(const stdfs::path& zip, const ZipEntry& entry, const stdfs::path& out,
                          Meter& meter) {
  std::error_code ec;
  stdfs::create_directories(out.parent_path(), ec);
  std::ofstream stream(out, std::ios::binary | std::ios::trunc);
  bool written = static_cast<bool>(stream);
  REX_TRY_VOID(ReadZipEntry(zip, entry, [&](std::span<const u8> piece) {
    stream.write(reinterpret_cast<const char*>(piece.data()),
                 static_cast<std::streamsize>(piece.size()));
    written = static_cast<bool>(stream);
    return meter.Add(piece.size()) && written;
  }));
  stream.close();
  if (meter.stopped) {
    return Fail(std::string(kStopped));
  }
  if (!written || !stream) {
    return Fail(std::format("cannot write '{}'", out.string()));
  }
  return Ok();
}

/** The package as a file on disk: the file itself, or its entries unpacked out of the zip. */
Result<stdfs::path> Materialise(const Package& package, const stdfs::path& folder, Meter& meter) {
  if (package.zip_entry.empty()) {
    return package.path;
  }
  REX_TRY(auto entries, ListZip(package.path));
  // Only the last component of an entry name reaches the disk.
  const std::string leaf = package.zip_entry.substr(package.zip_entry.rfind('/') + 1);
  if (!IsSafeName(leaf)) {
    return Fail(std::format("'{}': bad entry name", package.path.string()));
  }
  const stdfs::path file = folder / leaf;
  const std::string data = package.zip_entry + ".data/";
  meter.what = package.name;
  bool found = false;
  for (const ZipEntry& entry : entries) {
    if (entry.name == package.zip_entry) {
      REX_TRY_VOID(WriteZipFile(package.path, entry, file, meter));
      found = true;
    } else if (entry.name.starts_with(data)) {
      const std::string part = entry.name.substr(data.size());
      if (IsSafeName(part)) {
        REX_TRY_VOID(
            WriteZipFile(package.path, entry, folder / (leaf + ".data") / part, meter));
      }
    }
  }
  if (!found) {
    return Fail(std::format("'{}' no longer holds '{}'", package.path.string(), package.zip_entry));
  }
  return file;
}

Result<std::string> Sha256(const fs::IContainerImage& image, const fs::ContainerNode& node) {
  EXCRYPT_SHA256_STATE state;
  ExCryptSha256Init(&state);
  std::vector<u8> chunk(kChunk);
  for (u64 offset = 0; offset < node.info.size;) {
    REX_TRY(const size_t read, image.Read(node, offset, chunk));
    if (read == 0) {
      return Fail(std::format("'{}' is cut short", node.info.name));
    }
    ExCryptSha256Update(&state, chunk.data(), static_cast<u32>(read));
    offset += read;
  }
  std::array<u8, 32> digest{};
  ExCryptSha256Final(&state, digest.data(), static_cast<u32>(digest.size()));
  return Hex(digest);
}

bool SameHex(std::string_view a, std::string_view b) {
  return std::ranges::equal(a, b, [](char x, char y) {
    return std::toupper(static_cast<unsigned char>(x)) ==
           std::toupper(static_cast<unsigned char>(y));
  });
}

struct Opened {
  Package package;
  std::unique_ptr<fs::IContainerImage> image;
};

/** The first candidate that holds every checked file with the expected contents. */
Result<Opened> Pick(const std::vector<Package>& candidates, const std::vector<FileCheck>& checks,
                    fs::IFileSystemFactory& factory, const stdfs::path& work, Meter& meter) {
  std::string why;
  for (size_t index = 0; index < candidates.size(); ++index) {
    const Package& package = candidates[index];
    const stdfs::path folder = work / "unzip" / std::to_string(index);
    auto file = Materialise(package, folder, meter);
    if (!file) {
      why += "\n  " + file.error().message;
      continue;
    }
    auto image = factory.OpenContainer(*file);
    if (!image) {
      why += std::format("\n  {}: {}", package.path.string(), image.error().message);
      continue;
    }
    std::string wrong;
    for (const FileCheck& check : checks) {
      const fs::ContainerNode* node = (*image)->Find(check.path);
      if (!node) {
        wrong = std::format("has no '{}'", check.path);
        break;
      }
      auto hash = Sha256(**image, *node);
      if (!hash) {
        wrong = std::format("'{}' cannot be read", check.path);
        break;
      }
      if (!SameHex(*hash, check.sha256)) {
        wrong = std::format("'{}' is a different version", check.path);
        break;
      }
    }
    if (wrong.empty()) {
      return Opened{package, std::move(*image)};
    }
    why += std::format("\n  {} ({}): {}", package.name, package.path.string(), wrong);
    std::error_code ec;
    stdfs::remove_all(folder, ec);
  }
  return Fail(why);
}

/** Bytes Unpack writes for an image. */
u64 UnpackedSize(const fs::IContainerImage& image) {
  const auto nodes = image.GetNodes();
  std::vector<bool> skipped(nodes.size());
  u64 bytes = 0;
  for (size_t index = 1; index < nodes.size(); ++index) {
    const fs::ContainerNode& node = nodes[index];
    skipped[index] = node.parent >= index || skipped[node.parent] ||
                     (node.parent == 0 && node.info.name == kSystemUpdate);
    if (!skipped[index] && !HasFlags(node.info.attributes, fs::FileAttributes::kDirectory)) {
      bytes += node.info.size;
    }
  }
  return bytes;
}

Result<void> Unpack(const fs::IContainerImage& image, const stdfs::path& to, Meter& meter) {
  const auto nodes = image.GetNodes();
  std::vector<std::optional<stdfs::path>> host(nodes.size());
  host[0] = to;
  std::error_code ec;
  stdfs::create_directories(to, ec);
  std::vector<u8> chunk(kChunk);
  for (size_t index = 1; index < nodes.size(); ++index) {
    const fs::ContainerNode& node = nodes[index];
    if (node.parent >= index) {
      return Fail("the package's folders are out of order");
    }
    // The console's own update on the disc is no part of the game.
    if (!host[node.parent] || (node.parent == 0 && node.info.name == kSystemUpdate)) {
      continue;
    }
    if (!IsSafeName(node.info.name)) {
      return Fail(std::format("the package holds a file named '{}'", node.info.name));
    }
    host[index] = *host[node.parent] / node.info.name;
    if (HasFlags(node.info.attributes, fs::FileAttributes::kDirectory)) {
      stdfs::create_directories(*host[index], ec);
      if (ec) {
        return Fail(std::format("cannot create '{}'", host[index]->string()));
      }
      continue;
    }
    std::ofstream stream(*host[index], std::ios::binary | std::ios::trunc);
    for (u64 offset = 0; stream && offset < node.info.size;) {
      REX_TRY(const size_t read, image.Read(node, offset, chunk));
      if (read == 0) {
        return Fail(std::format("'{}' is cut short in the package", node.info.name));
      }
      stream.write(reinterpret_cast<const char*>(chunk.data()), static_cast<std::streamsize>(read));
      offset += read;
      if (!meter.Add(read)) {
        return Fail(std::string(kStopped));
      }
    }
    stream.close();
    if (!stream) {
      return Fail(std::format("cannot write '{}'", host[index]->string()));
    }
  }
  return Ok();
}

std::string MarkerText(const Spec& spec) {
  std::string text = std::format("rexinstall 1\ntitle {:08X}\n", spec.title_id);
  for (const FileCheck& check : spec.game_checks) {
    text += std::format("game {} {}\n", check.sha256, check.path);
  }
  for (const FileCheck& check : spec.update_checks) {
    text += std::format("update {} {}\n", check.sha256, check.path);
  }
  text += std::format("update_dir {}\n", spec.update_dir);
  return text;
}

Result<void> Move(const stdfs::path& from, const stdfs::path& to) {
  std::error_code ec;
  stdfs::remove_all(to, ec);
  stdfs::create_directories(to.parent_path(), ec);
  stdfs::rename(from, to, ec);
  if (ec) {
    return Fail(std::format("cannot move '{}' to '{}'", from.string(), to.string()));
  }
  return Ok();
}

Result<void> WriteText(const stdfs::path& path, std::string_view text) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << text;
  stream.close();
  if (!stream) {
    return Fail(std::format("cannot write '{}'", path.string()));
  }
  return Ok();
}

/** A line naming an add-on source as it is now: a changed file is tried again. */
std::string FailedLine(const Package& addon) {
  std::error_code ec;
  const auto size = stdfs::file_size(addon.path, ec);
  const auto time = stdfs::last_write_time(addon.path, ec).time_since_epoch().count();
  return std::format("{} {} {} {}", addon.content_id, size, static_cast<long long>(time),
                     addon.path.string());
}

std::vector<std::string> ReadLines(const stdfs::path& path) {
  std::vector<std::string> lines;
  std::ifstream stream(path, std::ios::binary);
  for (std::string line; std::getline(stream, line);) {
    lines.push_back(line);
  }
  return lines;
}

/** Removes the work folder however the install ends. */
struct WorkFolder {
  stdfs::path path;
  ~WorkFolder() {
    std::error_code ec;
    stdfs::remove_all(path, ec);
  }
};

Result<void> CopyFile(const stdfs::path& from, const stdfs::path& to, Meter& meter) {
  std::error_code ec;
  stdfs::create_directories(to.parent_path(), ec);
  std::ifstream in(from, std::ios::binary);
  std::ofstream out(to, std::ios::binary | std::ios::trunc);
  std::vector<char> chunk(kChunk);
  while (in && out) {
    in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    out.write(chunk.data(), in.gcount());
    if (!meter.Add(static_cast<u64>(in.gcount()))) {
      return Fail(std::string(kStopped));
    }
  }
  out.close();
  if (!in.eof() || !out) {
    return Fail(std::format("cannot copy '{}'", from.string()));
  }
  return Ok();
}

/**
 * The file name an add-on installs under: the console's own name when the source still carries it
 * (40 to 42 hex digits), else the content id.
 */
std::string AddonName(const Package& addon) {
  const std::string from =
      addon.zip_entry.empty() ? addon.path.filename().string()
                              : addon.zip_entry.substr(addon.zip_entry.rfind('/') + 1);
  const bool console =
      from.size() >= 40 && from.size() <= 42 && std::ranges::all_of(from, [](char c) {
        return std::isxdigit(static_cast<unsigned char>(c)) != 0;
      });
  return console ? from : addon.content_id;
}

Result<void> InstallAddon(const Package& addon, const stdfs::path& work, const stdfs::path& dest,
                          Meter& meter) {
  const stdfs::path folder = work / "addon";
  std::error_code ec;
  stdfs::remove_all(folder, ec);
  REX_TRY(const stdfs::path file, Materialise(addon, folder / "unzip", meter));
  const std::string name = AddonName(addon);
  const stdfs::path staged = folder / name;
  meter.what = addon.name;
  if (addon.zip_entry.empty()) {
    REX_TRY_VOID(CopyFile(file, staged, meter));
    for (stdfs::directory_iterator it(file.string() + ".data", ec), end; !ec && it != end;
         it.increment(ec)) {
      REX_TRY_VOID(CopyFile(it->path(),
                            folder / (name + ".data") / it->path().filename(), meter));
    }
  } else {
    REX_TRY_VOID(Move(file, staged));
    if (stdfs::exists(file.string() + ".data", ec)) {
      REX_TRY_VOID(Move(file.string() + ".data", folder / (name + ".data")));
    }
  }
  const stdfs::path addons = dest / "addons";
  if (stdfs::exists(folder / (name + ".data"), ec)) {
    REX_TRY_VOID(Move(folder / (name + ".data"), addons / (name + ".data")));
  }
  // The package file last: its presence marks the add-on as installed.
  REX_TRY_VOID(Sync(dest));
  return Move(staged, addons / name);
}

}  // namespace

ScanResult Scan(std::span<const stdfs::path> roots, int max_depth) {
  ScanResult result;
  for (const stdfs::path& root : roots) {
    ScanPath(root, max_depth, result);
  }
  return result;
}

Selection Select(const Spec& spec, const ScanResult& scan) {
  Selection selection;
  std::set<std::string> addons;
  auto media_ok = [&](u32 media) {
    return spec.media_ids.empty() || std::ranges::find(spec.media_ids, media) != spec.media_ids.end();
  };
  for (const Package& package : scan.packages) {
    if (package.title_id != spec.title_id) {
      continue;
    }
    switch (package.kind) {
      case PackageKind::kGame:
        if (media_ok(package.media_id)) {
          selection.games.push_back(package);
        }
        break;
      case PackageKind::kTitleUpdate:
        if (!spec.update_checks.empty() && (package.media_id == 0 || media_ok(package.media_id))) {
          selection.updates.push_back(package);
        }
        break;
      case PackageKind::kAddon:
        if (addons.insert(package.content_id).second) {
          selection.addons.push_back(package);
        }
        break;
    }
  }
  // Loose files before zipped ones (nothing to unpack first), then the newest update.
  std::ranges::stable_sort(selection.games, {},
                           [](const Package& p) { return !p.zip_entry.empty(); });
  std::ranges::stable_sort(selection.updates, std::ranges::greater{}, &Package::version);
  return selection;
}

bool IsInstalled(const Spec& spec, const stdfs::path& dest) {
  std::ifstream stream(dest / kMarker, std::ios::binary);
  if (!stream) {
    return false;
  }
  const std::string text((std::istreambuf_iterator<char>(stream)), {});
  std::error_code ec;
  return text == MarkerText(spec) && stdfs::is_directory(dest / "game", ec);
}

Result<InstallReport> Install(const Spec& spec, const Selection& selection,
                              fs::IFileSystemFactory& factory, const stdfs::path& dest,
                              const Progress& progress) {
  InstallReport report;
  std::error_code ec;
  const stdfs::path work = dest / kWork;
  const bool installed = IsInstalled(spec, dest);
  if (spec.update_dir != "update" && spec.update_dir != "game") {
    return Fail("the update folder must be 'update' or 'game'");
  }
  if (!installed) {
    if (selection.games.empty()) {
      return Fail(std::format("No copy of the game (title {:08X}) was found.", spec.title_id));
    }
    if (!spec.update_checks.empty() && selection.updates.empty()) {
      return Fail(std::format("The title update for this game (title {:08X}) was not found.",
                              spec.title_id));
    }
    // Game folders that no marker accounts for are not ours to replace.
    if (!stdfs::exists(dest / kMarker, ec) &&
        (stdfs::exists(dest / "game", ec) || stdfs::exists(dest / "update", ec))) {
      return Fail(std::format("'{}' already holds files the installer did not make", dest.string()));
    }
  }
  // What an interrupted install left behind.
  stdfs::remove_all(work, ec);
  // What is already there, by content id: the player may have renamed or re-zipped a source.
  std::set<std::string> present;
  if (installed) {
    const std::array<stdfs::path, 1> folder{dest / "addons"};
    for (const Package& package : Scan(folder, 0).packages) {
      present.insert(package.content_id);
    }
  }
  const std::vector<std::string> failed = ReadLines(dest / kFailed);
  std::vector<Package> addons;
  for (const Package& addon : selection.addons) {
    if (!present.contains(addon.content_id) && std::ranges::count(failed, FailedLine(addon)) < kTries) {
      addons.push_back(addon);
    }
  }
  if (installed && addons.empty()) {
    return report;
  }

  Meter meter{progress};
  auto size_of = [](const Package& package) {
    // A zipped game or update is written twice: out of the zip, then unpacked.
    const bool twice = !package.zip_entry.empty() && package.kind != PackageKind::kAddon;
    return twice ? package.size * 2 : package.size;
  };
  u64 game_size = 0;
  if (!installed) {
    game_size = size_of(selection.games.front());
    if (!selection.updates.empty()) {
      game_size += size_of(selection.updates.front());
    }
  }
  stdfs::create_directories(dest, ec);
  const auto space = stdfs::space(dest, ec);
  const u64 free_bytes = ec ? ~u64{0} : space.available;
  if (free_bytes < game_size) {
    return Fail(std::format("Not enough free space: {} MB needed, {} MB free.", game_size >> 20,
                            free_bytes >> 20));
  }
  // An add-on that does not fit is left out; the game still starts.
  u64 needed = game_size;
  std::erase_if(addons, [&](const Package& addon) {
    if (needed + size_of(addon) <= free_bytes) {
      needed += size_of(addon);
      return false;
    }
    report.notes.push_back(std::format("{}: not enough free space, {} MB needed", addon.name,
                                       size_of(addon) >> 20));
    return true;
  });
  meter.total = needed;
  if (installed && addons.empty()) {
    return report;
  }

  const WorkFolder cleanup{work};
  stdfs::create_directories(work, ec);
  if (ec) {
    const std::string why = std::format("cannot write to '{}'", dest.string());
    if (installed) {
      report.notes.push_back(why);
      return report;
    }
    return Fail(why);
  }

  if (!installed) {
    auto game = Pick(selection.games, spec.game_checks, factory, work / "game-source", meter);
    if (!game) {
      return Fail("No usable copy of the game:" + game.error().message);
    }
    std::optional<Opened> update;
    if (!spec.update_checks.empty()) {
      auto picked =
          Pick(selection.updates, spec.update_checks, factory, work / "update-source", meter);
      if (!picked) {
        return Fail("No usable title update:" + picked.error().message);
      }
      update = std::move(*picked);
    }
    // Now the packages are open, what is left to write is known exactly: a package on disk is
    // larger than its files.
    meter.total = meter.done + UnpackedSize(*game->image) +
                  (update ? UnpackedSize(*update->image) : 0);
    for (const Package& addon : addons) {
      meter.total += addon.size;
    }
    meter.what = game->package.name;
    REX_TRY_VOID(Unpack(*game->image, work / "game", meter));
    if (update) {
      meter.what = update->package.name;
      REX_TRY_VOID(Unpack(*update->image, work / spec.update_dir, meter));
    }
    // Unfinished until the moves are done: a stop between them installs again.
    REX_TRY_VOID(Sync(dest));
    REX_TRY_VOID(WriteText(dest / kMarker, kUnfinished));
    REX_TRY_VOID(Sync(dest));
    REX_TRY_VOID(Move(work / "game", dest / "game"));
    stdfs::remove_all(dest / "update", ec);
    if (stdfs::exists(work / "update", ec)) {
      REX_TRY_VOID(Move(work / "update", dest / "update"));
    }
  }
  for (const Package& addon : addons) {
    if (meter.stopped) {
      return Fail(std::string(kStopped));
    }
    auto added = InstallAddon(addon, work, dest, meter);
    if (added) {
      report.installed_addons.push_back(addon.name);
    } else if (!meter.stopped) {
      // A bad add-on does not stop the game from being played.
      report.notes.push_back(std::format("{}: {}", addon.name, added.error().message));
      // Counted only for the source: a full or failing install disk is another matter.
      if (added.error().category == ErrorCategory::kIO) {
        std::ofstream(dest / kFailed, std::ios::binary | std::ios::app) << FailedLine(addon) << '\n';
      }
    }
  }
  if (meter.stopped) {
    return Fail(std::string(kStopped));
  }
  if (!installed) {
    REX_TRY_VOID(Sync(dest));
    REX_TRY_VOID(WriteText(dest / kMarker, MarkerText(spec)));
    REX_TRY_VOID(Sync(dest));
    report.installed_game = true;
  }
  return report;
}

}  // namespace rex::install
