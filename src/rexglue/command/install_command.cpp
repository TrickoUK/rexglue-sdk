#include "install_command.h"

#include <charconv>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <CLI/CLI.hpp>
#include <format>

#include <rex/filesystem/file_system_factory.h>
#include <rex/install/install.h>
#include <rex/module.h>
#include <rex/result.h>

#include "codegen/tool_runtime.h"

namespace rexglue::cli {

namespace {

struct InstallOptions {
  std::vector<std::string> sources;
  std::string destination;
  std::string title;
  std::vector<std::string> media;
  std::vector<std::string> checks;
  std::vector<std::string> update_checks;
  std::string update_dir = "update";
};

const char* KindName(rex::install::PackageKind kind) {
  switch (kind) {
    case rex::install::PackageKind::kGame:
      return "game";
    case rex::install::PackageKind::kTitleUpdate:
      return "update";
    case rex::install::PackageKind::kAddon:
      return "add-on";
  }
  return "?";
}

rex::Result<rex::u32> Id(const std::string& text) {
  rex::u32 value = 0;
  const char* end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value, 16);
  if (parsed.ec != std::errc() || parsed.ptr != end) {
    return rex::Err<rex::u32>(rex::ErrorCategory::kConfig, std::format("'{}' is not a hex id", text));
  }
  return value;
}

/** Splits "path=sha256" arguments. */
rex::Result<std::vector<rex::install::FileCheck>> Checks(const std::vector<std::string>& values) {
  std::vector<rex::install::FileCheck> checks;
  for (const std::string& value : values) {
    const size_t at = value.rfind('=');
    if (at == std::string::npos) {
      return rex::Err<std::vector<rex::install::FileCheck>>(
          rex::ErrorCategory::kConfig, std::format("'{}' is not path=sha256", value));
    }
    checks.push_back({value.substr(0, at), value.substr(at + 1)});
  }
  return checks;
}

rex::Result<void> Run(const InstallOptions& args, rex::codegen::ToolApp& tools) {
  std::vector<std::filesystem::path> roots(args.sources.begin(), args.sources.end());
  const rex::install::ScanResult scan = rex::install::Scan(roots);
  for (const auto& package : scan.packages) {
    std::printf("%-6s title %08X media %08X version %08X %llu bytes '%s' %s%s%s\n",
                KindName(package.kind), package.title_id, package.media_id, package.version,
                static_cast<unsigned long long>(package.size), package.name.c_str(),
                package.path.string().c_str(), package.zip_entry.empty() ? "" : " : ",
                package.zip_entry.c_str());
  }
  for (const auto& note : scan.notes) {
    std::printf("note: %s\n", note.c_str());
  }
  if (args.destination.empty()) {
    return rex::Ok();
  }
  rex::install::Spec spec;
  REX_TRY(spec.title_id, Id(args.title));
  for (const std::string& media : args.media) {
    REX_TRY(const rex::u32 id, Id(media));
    spec.media_ids.push_back(id);
  }
  REX_TRY(spec.game_checks, Checks(args.checks));
  REX_TRY(spec.update_checks, Checks(args.update_checks));
  spec.update_dir = args.update_dir;

  REX_TRY_VOID(tools.Start());
  auto* files = REX_INTERFACE(rex::filesystem::IFileSystemFactory);
  if (!files) {
    return rex::Err<void>(rex::ErrorCategory::kModule, "the file system module is not running");
  }
  int shown = -1;
  REX_TRY(const auto report,
          rex::install::Install(
              spec, rex::install::Select(spec, scan), *files, args.destination,
              [&](rex::u64 done, rex::u64 total, std::string_view what) {
                const int percent = total ? static_cast<int>(done * 100 / total) : 100;
                if (percent / 10 != shown / 10) {
                  shown = percent;
                  std::printf("%3d%% %.*s\n", percent, static_cast<int>(what.size()), what.data());
                  std::fflush(stdout);
                }
                return true;
              }));
  std::printf("game installed: %s\n", report.installed_game ? "yes" : "no (already there)");
  for (const auto& name : report.installed_addons) {
    std::printf("add-on installed: %s\n", name.c_str());
  }
  for (const auto& note : report.notes) {
    std::printf("note: %s\n", note.c_str());
  }
  return rex::Ok();
}

}  // namespace

void RegisterInstall(CLI::App& parent, const CLIContext& ctx, DeferredAction& pending) {
  auto* command = parent
                      .add_subcommand("install",
                                      "List a title's packages, or check and unpack them (--to)")
                      ->fallthrough();
  auto args = std::make_shared<InstallOptions>();
  command->add_option("sources", args->sources, "Folders, packages or zips to search")
      ->type_name("PATH")
      ->required();
  auto* to = command->add_option("--to", args->destination, "Folder to install into")
                 ->type_name("PATH");
  auto* title = command->add_option("--title", args->title, "Title id, hex");
  to->needs(title);
  command->add_option("--media", args->media, "Accepted game media id, hex");
  command->add_option("--check", args->checks, "path=sha256 the game package must hold");
  command->add_option("--update-check", args->update_checks,
                      "path=sha256 the title update must hold");
  command->add_option("--update-dir", args->update_dir, "Where the update unpacks: update or game");
  command->callback([args, &pending, tools = ctx.tools]() {
    pending = [args, tools]() { return Run(*args, *tools); };
  });
}

}  // namespace rexglue::cli
