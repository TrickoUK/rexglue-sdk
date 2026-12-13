/**
 * @file        tests/unit/kernel/module_object_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <rex/logging/logger.h>
#include <rex/ppc/call.h>
#include <rex/filesystem/xex.h>
#include <rex/kernel/types/xex.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/module.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/heap.h>
#include <rex/utility.h>
#include <rex/filesystem/mount.h>
#include <rex/kernel/guest_allocator.h>

#include "base/xex_builder.h"
#include "filesystem/xex_image.h"
#include "kernel/kernel_fixture.h"
#include "kernel/title_image.h"
#include "kernel/xboxkrnl/loaded_command_line.h"
#include "pe/pe_image.h"
#include "kernel/module_registry.h"
#include "kernel/title_state.h"

namespace {

using rex::kernel::ModuleFormat;
using rex::kernel::ModuleObject;
using rex::kernel::ModuleType;

class CountingModule : public rex::kernel::GuestModule {
 public:
  CountingModule(rex::kernel::FunctionDispatcher* dispatcher, u32* destroyed)
      : GuestModule(dispatcher), destroyed_(destroyed) {}
  ~CountingModule() override { ++*destroyed_; }
  const std::string& GetName() const override { return name_; }
  bool IsExecutable() const override { return false; }

 private:
  std::string name_ = "counting";
  u32* destroyed_;
};

class WatchedXEXModule : public rex::kernel::XEXModule {
 public:
  WatchedXEXModule(rex::kernel::TitleRuntime& runtime, u32* destroyed, bool* loaded_at_destroy)
      : XEXModule(StateOf(runtime).GetFunctionDispatcher(), runtime),
        destroyed_(destroyed),
        loaded_at_destroy_(loaded_at_destroy) {}
  ~WatchedXEXModule() override {
    ++*destroyed_;
    *loaded_at_destroy_ = IsLoaded();
  }

 private:
  u32* destroyed_;
  bool* loaded_at_destroy_;
};

}  // namespace

REX_TEST_CASE("A user module object frees its loaded module when it is destroyed",
              "[kernel][module]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
  u32 destroyed = 0;
  const rex::kernel::X_HANDLE handle = rex::kernel::CreateModule(runtime, ModuleType::kUser);
  REQUIRE(handle != 0);
  {
    auto module = runtime.GetObjectTable().Get<ModuleObject>(handle);
    REQUIRE(module);
    module->user.module_format = ModuleFormat::kELF;
    module->processor_module =
        std::make_unique<CountingModule>(StateOf(runtime).GetFunctionDispatcher(), &destroyed);
  }
  CHECK(destroyed == 0);
  rex::kernel::CloseOwned(runtime.GetObjectTable(), handle);
  CHECK(destroyed == 1);
}

REX_TEST_CASE("A user module object unloads its XEX image before freeing the module",
              "[kernel][module]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
  rex::test::XEXSpec spec;
  spec.image = rex::test::TestImage(0x1000);
  const auto file = rex::test::BuildXEX(spec);
  u32 destroyed = 0;
  bool loaded_at_destroy = true;
  auto xex = std::make_unique<WatchedXEXModule>(runtime, &destroyed, &loaded_at_destroy);
  REQUIRE(xex->Load("watched", "game:\\watched.xex", file.data(), file.size()));
  rex::kernel::BaseHeap* heap = StateOf(runtime).GetAddressSpace()->LookupHeap(spec.load_address);
  rex::kernel::HeapAllocation info{};
  REQUIRE(heap->QueryRegionInfo(spec.load_address, &info));
  REQUIRE(info.state != 0);

  const rex::kernel::X_HANDLE handle = rex::kernel::CreateModule(runtime, ModuleType::kUser);
  REQUIRE(handle != 0);
  {
    auto module = runtime.GetObjectTable().Get<ModuleObject>(handle);
    REQUIRE(module);
    module->user.module_format = ModuleFormat::kXEX;
    module->processor_module = std::move(xex);
  }
  rex::kernel::CloseOwned(runtime.GetObjectTable(), handle);
  CHECK(destroyed == 1);
  CHECK_FALSE(loaded_at_destroy);
  REQUIRE(heap->QueryRegionInfo(spec.load_address, &info));
  CHECK(info.state == 0);
}

namespace {
void ExportedFunction(PPCContext& ctx, u8*) {
  ctx.r3.u64 = 0;
}

constexpr u32 kExportImageBase = 0x8F000000;
constexpr u32 kExportImageSize = 0x2000;
constexpr u32 kExportTableOffset = 0x1200;
constexpr u32 kExportFunctionOffset = 0x1100;
constexpr u32 kExportOrdinal = 1;

std::vector<u8> BuildExportImage() {
  std::vector<u8> image(kExportImageSize, 0);
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image.data());
  dos->e_magic = IMAGE_DOS_SIGNATURE;
  dos->e_cblp = 0x90;
  dos->e_lfanew = 0x80;
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(image.data() + 0x80);
  nt->Signature = IMAGE_NT_SIGNATURE;
  nt->FileHeader.Machine = IMAGE_FILE_MACHINE_POWERPCBE;
  nt->FileHeader.NumberOfSections = 1;
  nt->FileHeader.SizeOfOptionalHeader = IMAGE_SIZEOF_NT_OPTIONAL_HEADER;
  nt->FileHeader.Characteristics = IMAGE_FILE_32BIT_MACHINE;
  nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
  nt->OptionalHeader.Subsystem = IMAGE_SUBSYSTEM_XBOX;
  nt->OptionalHeader.SizeOfHeaders = 0x1000;
  auto* section = reinterpret_cast<IMAGE_SECTION_HEADER*>(image.data() + 0x80 + 24 +
                                                          IMAGE_SIZEOF_NT_OPTIONAL_HEADER);
  std::memcpy(section->Name, ".text", 5);
  section->VirtualAddress = 0x1000;
  section->Misc.VirtualSize = 0x1000;
  section->Characteristics = rex::filesystem::kPESectionMemoryExecute;
  return image;
}
}  // namespace

REX_TEST_CASE("A user module hands the same thunk to a caller that asks for an ordinal again",
              "[kernel][module]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
  rex::test::XEXSpec spec;
  spec.load_address = kExportImageBase;
  spec.image = BuildExportImage();
  rex::test::PutBE32(spec.image, kExportTableOffset + 0x20, kExportImageBase >> 16);
  rex::test::PutBE32(spec.image, kExportTableOffset + 0x24, 1);
  rex::test::PutBE32(spec.image, kExportTableOffset + 0x28, kExportOrdinal);
  rex::test::PutBE32(spec.image, kExportTableOffset + 0x2C, kExportFunctionOffset);
  spec.export_table = kExportImageBase + kExportTableOffset;
  const auto file = rex::test::BuildXEX(spec);
  auto xex =
      std::make_unique<rex::kernel::XEXModule>(StateOf(runtime).GetFunctionDispatcher(), runtime);
  REQUIRE(xex->Load("exporter", "game:\\exporter.xex", file.data(), file.size()));
  REQUIRE(xex->LoadContinue());
  auto* dispatcher = StateOf(runtime).GetFunctionDispatcher();
  REQUIRE(dispatcher->SetFunction(kExportImageBase + kExportFunctionOffset, &ExportedFunction));

  const rex::kernel::X_HANDLE handle = rex::kernel::CreateModule(runtime, ModuleType::kUser);
  REQUIRE(handle != 0);
  {
    auto module = runtime.GetObjectTable().Get<ModuleObject>(handle);
    REQUIRE(module);
    module->user.module_format = ModuleFormat::kXEX;
    module->processor_module = std::move(xex);

    const u32 caller = kExportImageBase + 0x104;
    const u32 first = module->GetExportAddress(runtime, kExportOrdinal, caller);
    CHECK(first != 0);
    CHECK(first != kExportImageBase + kExportFunctionOffset);
    CHECK(module->GetExportAddress(runtime, kExportOrdinal, caller) == first);

    module->InvalidateThunkCache(first, first + 4);
    const u32 renewed = module->GetExportAddress(runtime, kExportOrdinal, caller);
    CHECK(renewed != 0);
    CHECK(renewed != first);
    CHECK(module->GetExportAddress(runtime, kExportOrdinal, caller) == renewed);
  }
  rex::kernel::CloseOwned(runtime.GetObjectTable(), handle);
}

REX_TEST_CASE("The exception directory is read from the cached PE info when the header is zeroed",
              "[kernel][module]") {
  constexpr u32 kDirectoryRva = 0x1800;
  constexpr u32 kDirectorySize = 0x20;
  rex::test::KernelFixture fixture;
  rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
  rex::test::XEXSpec spec;
  spec.load_address = kExportImageBase;
  spec.image = BuildExportImage();
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(spec.image.data() + 0x80);
  nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].VirtualAddress = kDirectoryRva;
  nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION].Size = kDirectorySize;
  const auto file = rex::test::BuildXEX(spec);
  rex::kernel::XEXModule xex(StateOf(runtime).GetFunctionDispatcher(), runtime);
  REQUIRE(xex.Load("exporter", "game:\\exporter.xex", file.data(), file.size()));
  REQUIRE(xex.LoadContinue());

  std::memset(StateOf(runtime).GetAddressSpace()->TranslateVirtual(kExportImageBase), 0, 0x1000);

  const rex::kernel::GuestModule& module = xex;
  CHECK(module.GetExceptionDirectoryRVA() == kDirectoryRva);
  CHECK(module.GetExceptionDirectorySize() == kDirectorySize);
  CHECK(module.GetExceptionDirectoryAddress() == kExportImageBase + kDirectoryRva);
}

namespace {

// Made-up module: the export image in one 64 KB page (the page size of this heap) and a delta patch
// whose header delta raises the image to two pages and the code section to cover both, as a title
// update that adds code does.
constexpr u32 kGrowPage = 0x10000;
constexpr u32 kGrownSize = 2 * kGrowPage;

struct GrowingPatch {
  std::vector<u8> base_file;
  std::vector<u8> patch_file;
};

GrowingPatch BuildGrowingPatch() {
  GrowingPatch out;
  rex::test::XEXSpec base_spec;
  base_spec.load_address = kExportImageBase;
  base_spec.page_size_4kb = false;
  base_spec.image = BuildExportImage();
  out.base_file = rex::test::BuildXEX(base_spec);
  auto base_image = rex::filesystem::XEXImage::Parse(out.base_file);
  REQUIRE(base_image);

  // Header delta records (old, new, length, compressed) each writing one big-endian word through
  // a stored LZX stream: the security info's image size and the one page descriptor.
  const auto& file = out.base_file;
  const u32 security =
      (u32{file[0x10]} << 24) | (u32{file[0x11]} << 16) | (u32{file[0x12]} << 8) | u32{file[0x13]};
  auto descriptor = rex::test::BuildPatchDescriptor(*base_image);
  descriptor.resize(0x4C);
  auto write_word = [&](u32 offset, u32 value) {
    std::vector<u8> word(4, 0);
    rex::test::PutBE32(word, 0, value);
    const auto stream = rex::test::LZXStoredStream(word);
    const size_t at = descriptor.size();
    descriptor.resize(at + 12, 0);
    rex::test::PutBE32(descriptor, at, offset);
    rex::test::PutBE32(descriptor, at + 4, offset);
    rex::test::PutBE16(descriptor, at + 8, 4);
    rex::test::PutBE16(descriptor, at + 10, static_cast<u16>(stream.size()));
    descriptor.insert(descriptor.end(), stream.begin(), stream.end());
  };
  write_word(security + 0x4, kGrownSize);
  write_word(security + 0x184, ((kGrownSize / kGrowPage) << 4) | rex::kernel::kXEXSectionCode);
  descriptor.resize(descriptor.size() + 12, 0);
  rex::test::PutBE32(descriptor, 0x0, static_cast<u32>(descriptor.size()));

  rex::test::XEXSpec patch_spec;
  patch_spec.module_flags = rex::kernel::kXEXModulePatchDelta;
  patch_spec.compression = rex::kernel::kXEXCompressionDelta;
  patch_spec.patch_descriptor = descriptor;
  patch_spec.patch_body = rex::test::BuildPatchBody(0x3000, 0x3800);
  out.patch_file = rex::test::BuildXEX(patch_spec);
  return out;
}

}  // namespace

REX_TEST_CASE("A patch that grows the image maps the patched module as one region",
              "[kernel][module][xex]") {
  // The loader maps the patched module as one image: one allocation of the new size, so the code
  // range crossing the old end is protected, and unloading frees all of it.
  rex::test::KernelFixture fixture;
  rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
  const auto files = BuildGrowingPatch();
  std::vector<rex::log::CapturedMessage> entries;
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);

  auto* dispatcher = StateOf(runtime).GetFunctionDispatcher();
  rex::kernel::XEXModule module(dispatcher, runtime);
  REQUIRE(module.Load("grown", "game:\\grown.xex", files.base_file.data(), files.base_file.size()));
  const u32 base_size = module.GetImageSize();
  REQUIRE(base_size == kGrowPage);
  rex::kernel::XEXModule patch(dispatcher, runtime);
  REQUIRE(
      patch.Load("grown", "game:\\grown.xexp", files.patch_file.data(), files.patch_file.size()));
  REQUIRE(patch.ApplyPatch(&module) == 0);
  const u32 grown_size = module.GetImageSize();
  REQUIRE(grown_size == kGrownSize);
  REQUIRE(module.LoadContinue());

  auto* heap = StateOf(runtime).GetAddressSpace()->LookupHeap(kExportImageBase);
  rex::kernel::HeapAllocation info{};
  REQUIRE(heap->QueryRegionInfo(kExportImageBase + base_size, &info));
  CHECK(info.allocation_base == kExportImageBase);
  CHECK(info.allocation_size == grown_size);
  // Code pages past the old end are read only (writable_code_segments is off by default).
  CHECK(info.protect == rex::kernel::kMemoryProtectRead);
  sink_guard.Reset();
  sink.CopySince(0, entries);
  CHECK_FALSE(std::ranges::any_of(entries, [](const rex::log::CapturedMessage& entry) {
    return entry.text.find("could not protect") != std::string::npos ||
           entry.text.find("spanning regions") != std::string::npos;
  }));

  REQUIRE(module.Unload());
  REQUIRE(heap->QueryRegionInfo(kExportImageBase + base_size, &info));
  CHECK(info.state == 0);
}

REX_TEST_CASE("A patch that cannot grow the image leaves the module's allocation as it was",
              "[kernel][module][xex]") {
  // Something else holds the page after the image, so the patched image cannot be mapped: the
  // patch fails without releasing the image or touching the neighbour.
  rex::test::KernelFixture fixture;
  rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
  const auto files = BuildGrowingPatch();
  auto* dispatcher = StateOf(runtime).GetFunctionDispatcher();
  auto* heap = StateOf(runtime).GetAddressSpace()->LookupHeap(kExportImageBase);
  rex::kernel::XEXModule module(dispatcher, runtime);
  REQUIRE(module.Load("grown", "game:\\grown.xex", files.base_file.data(), files.base_file.size()));
  const u32 tail = kExportImageBase + kGrowPage;
  REQUIRE(heap->AllocFixed(tail, kGrowPage, kGrowPage,
                           rex::kernel::kMemoryAllocationReserve |
                               rex::kernel::kMemoryAllocationCommit,
                           rex::kernel::kMemoryProtectRead));

  std::vector<rex::log::CapturedMessage> entries;
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  rex::kernel::XEXModule patch(dispatcher, runtime);
  REQUIRE(
      patch.Load("grown", "game:\\grown.xexp", files.patch_file.data(), files.patch_file.size()));
  CHECK(patch.ApplyPatch(&module) == 6);
  sink_guard.Reset();
  sink.CopySince(0, entries);
  CHECK(std::ranges::any_of(entries, [](const rex::log::CapturedMessage& entry) {
    return entry.text.find("Unable to grow XEX memory") != std::string::npos &&
           entry.text.find("is in use") != std::string::npos;
  }));

  rex::kernel::HeapAllocation info{};
  REQUIRE(heap->QueryRegionInfo(kExportImageBase, &info));
  CHECK(info.allocation_base == kExportImageBase);
  CHECK(info.allocation_size == kGrowPage);
  CHECK(info.state != 0);
  REQUIRE(heap->QueryRegionInfo(tail, &info));
  CHECK(info.allocation_base == tail);
  CHECK(info.allocation_size == kGrowPage);
  CHECK(info.protect == rex::kernel::kMemoryProtectRead);

  REQUIRE(module.Unload());
  REQUIRE(heap->QueryRegionInfo(kExportImageBase, &info));
  CHECK(info.state == 0);
  REQUIRE(heap->QueryRegionInfo(tail, &info));
  CHECK(info.state != 0);
  heap->Release(tail);
}

REX_TEST_CASE("A section protect that fails is reported with its range and type",
              "[kernel][module][xex]") {
  // Made-up module whose page descriptor claims one more page than the image the file holds, so
  // the code range runs past the allocation and cannot be protected.
  rex::test::KernelFixture fixture;
  rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
  rex::test::XEXSpec spec;
  spec.load_address = kExportImageBase;
  spec.page_size_4kb = false;
  spec.image = BuildExportImage();
  auto file = rex::test::BuildXEX(spec);
  const u32 security =
      (u32{file[0x10]} << 24) | (u32{file[0x11]} << 16) | (u32{file[0x12]} << 8) | u32{file[0x13]};
  rex::test::PutBE32(file, security + 0x184, (2u << 4) | rex::kernel::kXEXSectionCode);

  std::vector<rex::log::CapturedMessage> entries;
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  rex::kernel::XEXModule module(StateOf(runtime).GetFunctionDispatcher(), runtime);
  REQUIRE(module.Load("short", "game:\\short.xex", file.data(), file.size()));
  REQUIRE(module.LoadContinue());
  sink_guard.Reset();
  sink.CopySince(0, entries);
  const std::string expected = std::format("XEX short: could not protect section pages {:08X}-{:08X} (type {})",
                                           kExportImageBase, kExportImageBase + 2 * kGrowPage,
                                           static_cast<u32>(rex::kernel::kXEXSectionCode));
  CHECK(std::ranges::any_of(entries, [&](const rex::log::CapturedMessage& entry) {
    return entry.text.find(expected) != std::string::npos;
  }));
  REQUIRE(module.Unload());
}

REX_TEST_CASE("Unloading a module whose load found its range in use leaves the range alone",
              "[kernel][module][xex]") {
  rex::test::KernelFixture fixture;
  rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
  auto* heap = StateOf(runtime).GetAddressSpace()->LookupHeap(kExportImageBase);
  REQUIRE(heap->AllocFixed(kExportImageBase, kGrowPage, kGrowPage,
                           rex::kernel::kMemoryAllocationReserve |
                               rex::kernel::kMemoryAllocationCommit,
                           rex::kernel::kMemoryProtectRead));
  rex::test::XEXSpec spec;
  spec.load_address = kExportImageBase;
  spec.image = BuildExportImage();
  const auto file = rex::test::BuildXEX(spec);
  rex::kernel::XEXModule module(StateOf(runtime).GetFunctionDispatcher(), runtime);
  REQUIRE_FALSE(module.Load("taken", "game:\\taken.xex", file.data(), file.size()));
  REQUIRE(module.Unload());
  rex::kernel::HeapAllocation info{};
  REQUIRE(heap->QueryRegionInfo(kExportImageBase, &info));
  CHECK(info.state != 0);
  CHECK(info.allocation_base == kExportImageBase);
  heap->Release(kExportImageBase);
}

REX_TEST_CASE("A module load never takes over a range in use, even with the heap takeover switch",
              "[kernel][module][xex]") {
  // REX_HEAP_FIXED_TAKEOVER=1 brings back AllocFixed's takeover for the guest; the loader checked
  // its range itself before and must still refuse.
  const char* previous = std::getenv("REX_HEAP_FIXED_TAKEOVER");
  const std::string saved = previous ? previous : "";
  const bool had = previous != nullptr;
  setenv("REX_HEAP_FIXED_TAKEOVER", "1", 1);
  rex::ScopeGuard switch_off([saved, had] {
    if (had) {
      setenv("REX_HEAP_FIXED_TAKEOVER", saved.c_str(), 1);
    } else {
      unsetenv("REX_HEAP_FIXED_TAKEOVER");
    }
  });
  rex::test::KernelFixture fixture;
  rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
  auto* heap = StateOf(runtime).GetAddressSpace()->LookupHeap(kExportImageBase);
  REQUIRE(heap->AllocFixed(kExportImageBase, kGrowPage, kGrowPage,
                           rex::kernel::kMemoryAllocationReserve |
                               rex::kernel::kMemoryAllocationCommit,
                           rex::kernel::kMemoryProtectRead));
  rex::test::XEXSpec spec;
  spec.load_address = kExportImageBase;
  spec.image = BuildExportImage();
  const auto file = rex::test::BuildXEX(spec);
  rex::kernel::XEXModule module(StateOf(runtime).GetFunctionDispatcher(), runtime);
  REQUIRE_FALSE(module.Load("taken", "game:\\taken.xex", file.data(), file.size()));
  rex::kernel::HeapAllocation info{};
  REQUIRE(heap->QueryRegionInfo(kExportImageBase, &info));
  CHECK(info.allocation_base == kExportImageBase);
  CHECK(info.allocation_size == kGrowPage);
  CHECK(info.protect == rex::kernel::kMemoryProtectRead);
  REQUIRE(module.Unload());
  heap->Release(kExportImageBase);
}

REX_TEST_CASE("A module load that fails after allocating its image frees the range",
              "[kernel][module][xex]") {
  // Made-up compressed module with a damaged block: Load allocates the image, then the decode
  // fails. The failed load must not leave the range allocated.
  rex::test::KernelFixture fixture;
  rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
  rex::test::XEXSpec spec;
  spec.load_address = kExportImageBase;
  spec.compression = rex::kernel::kXEXCompressionNormal;
  spec.image = BuildExportImage();
  auto file = rex::test::BuildXEX(spec);
  file[file.size() - 100] ^= 0xFF;

  const rex::kernel::X_HANDLE handle = rex::kernel::CreateModule(runtime, ModuleType::kUser);
  REQUIRE(handle != 0);
  {
    auto module = runtime.GetObjectTable().Get<ModuleObject>(handle);
    REQUIRE(module);
    CHECK(module->LoadFromMemory(runtime, file.data(), file.size()) ==
          rex::kernel::X_STATUS_UNSUCCESSFUL);
  }
  rex::kernel::CloseOwned(runtime.GetObjectTable(), handle);
  auto* heap = StateOf(runtime).GetAddressSpace()->LookupHeap(kExportImageBase);
  rex::kernel::HeapAllocation info{};
  REQUIRE(heap->QueryRegionInfo(kExportImageBase, &info));
  CHECK(info.state == 0);
}

REX_TEST_CASE("The loaded command line quotes the image name and appends the arguments",
              "[kernel][module]") {
  using rex::kernel::LoadedCommandLine;
  CHECK(LoadedCommandLine("game:\\title.xex", "") == "\"title.xex\"");
  CHECK(LoadedCommandLine("game:\\bin\\title.xex", "-level 2") == "\"title.xex\" -level 2");
  CHECK(LoadedCommandLine("game:\\default.xex", "") == "\"default.xex\"");
}

REX_TEST_CASE("The loaded command line fits the capacity for the longest image name",
              "[kernel][module]") {
  const std::string longest(kExLoadedImageNameSize - 1, 'a');
  CHECK(rex::kernel::LoadedCommandLine(longest, "-x").size() <
        rex::kernel::LoadedCommandLineCapacity("-x"));
}

namespace {

constexpr size_t kElfHeaderSize = 52;
constexpr size_t kElfProgramHeaderSize = 32;

void PutBE16(std::vector<u8>& bytes, size_t offset, u16 value) {
  bytes[offset] = static_cast<u8>(value >> 8);
  bytes[offset + 1] = static_cast<u8>(value);
}

void PutBE32(std::vector<u8>& bytes, size_t offset, u32 value) {
  PutBE16(bytes, offset, static_cast<u16>(value >> 16));
  PutBE16(bytes, offset + 2, static_cast<u16>(value));
}

std::vector<u8> MakeElf(u32 segment_type, u32 offset, u32 file_size, u32 align) {
  std::vector<u8> bytes(kElfHeaderSize + kElfProgramHeaderSize + 16);
  const u8 ident[] = {0x7F, 'E', 'L', 'F', 1, 2, 1};
  std::memcpy(bytes.data(), ident, sizeof(ident));
  PutBE16(bytes, 16, 2);
  PutBE16(bytes, 18, 20);
  PutBE32(bytes, 24, 0x82000000);
  PutBE32(bytes, 28, kElfHeaderSize);
  PutBE16(bytes, 40, kElfHeaderSize);
  PutBE16(bytes, 42, kElfProgramHeaderSize);
  PutBE16(bytes, 44, 1);
  PutBE32(bytes, kElfHeaderSize, segment_type);
  PutBE32(bytes, kElfHeaderSize + 4, offset);
  PutBE32(bytes, kElfHeaderSize + 8, 0x9F000000);
  PutBE32(bytes, kElfHeaderSize + 16, file_size);
  PutBE32(bytes, kElfHeaderSize + 20, file_size);
  PutBE32(bytes, kElfHeaderSize + 28, align);
  return bytes;
}

bool LoadElf(rex::test::KernelFixture& fixture, const std::vector<u8>& bytes) {
  rex::kernel::ELFModule module(StateOf(fixture.GetRuntime()).GetFunctionDispatcher());
  return module.Load("test.elf", "game:\\test.elf", bytes.data(), bytes.size());
}

}  // namespace

REX_TEST_CASE("An ELF with an unsupported header is refused instead of read out of bounds",
              "[kernel][module][elf]") {
  rex::test::KernelFixture fixture;
  CHECK(LoadElf(fixture, MakeElf(4, 0, 0, 0)));

  auto elf64 = MakeElf(4, 0, 0, 0);
  elf64[4] = 2;
  CHECK_FALSE(LoadElf(fixture, elf64));

  auto wide_entries = MakeElf(4, 0, 0, 0);
  PutBE16(wide_entries, 42, kElfProgramHeaderSize + 8);
  CHECK_FALSE(LoadElf(fixture, wide_entries));

  auto outside = MakeElf(4, 0, 0, 0);
  PutBE32(outside, 28, 0x1000);
  CHECK_FALSE(LoadElf(fixture, outside));

  auto many = MakeElf(4, 0, 0, 0);
  PutBE16(many, 44, 0xFFFF);
  CHECK_FALSE(LoadElf(fixture, many));

  auto truncated = MakeElf(4, 0, 0, 0);
  truncated.resize(kElfHeaderSize - 1);
  CHECK_FALSE(LoadElf(fixture, truncated));
}

REX_TEST_CASE("An ELF segment outside the file is refused", "[kernel][module][elf]") {
  rex::test::KernelFixture fixture;
  CHECK_FALSE(LoadElf(fixture, MakeElf(1, 0x10000, 0x100, 0x1000)));
  CHECK_FALSE(LoadElf(fixture, MakeElf(1, kElfHeaderSize, 0xFFFFFFF0, 0x1000)));
  CHECK_FALSE(LoadElf(fixture, MakeElf(1, 0, 0x10, 3)));
}

REX_TEST_CASE("A module that is not an XEX answers its XEX only calls with a failure",
              "[kernel][module]") {
  rex::test::KernelFixture fixture;
  ModuleObject module(&fixture.GetRuntime(), ModuleType::kUser);
  module.user.module_format = ModuleFormat::kELF;
  CHECK(module.GetXEX() == nullptr);
  CHECK(module.GetExportAddress("Export") == 0);
  CHECK(module.GetExportAddress(fixture.GetRuntime(), 1, 0) == 0);
  u32 section_data = 0;
  u32 section_size = 0;
  CHECK(module.GetSection("section", &section_data, &section_size) ==
        rex::kernel::X_STATUS_NOT_FOUND);
  void* header = nullptr;
  CHECK(module.GetOptHeader(rex::kernel::kXEXHeaderExecutionInfo, &header) ==
        rex::kernel::X_STATUS_UNSUCCESSFUL);

  ModuleObject undefined(&fixture.GetRuntime(), ModuleType::kUser);
  CHECK(undefined.GetXEX() == nullptr);
  CHECK(undefined.GetExportAddress("Export") == 0);
}

namespace {

rex::test::XEXSpec ExecutableSpec() {
  rex::test::XEXSpec spec;
  spec.load_address = rex::test::kTitleImageBase;
  spec.entry_point = rex::test::kTitleEntry;
  spec.image = rex::test::BuildTitleImage();
  return spec;
}

void WriteExecutable(const std::filesystem::path& root, const rex::test::XEXSpec& spec) {
  std::filesystem::create_directories(root / "scratch");
  const auto file = rex::test::BuildXEX(spec);
  std::ofstream(root / "scratch" / "default.xex", std::ios::binary)
      .write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

void LoadExecutable(rex::test::KernelFixture& fixture) {
  namespace fs = rex::filesystem;
  rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
  auto* file_system = StateOf(runtime).GetFileSystem();
  REQUIRE(file_system);
  REQUIRE(file_system->Mount({"\\Device\\Scratch",
                              fs::ProviderType::kHostDirectory,
                              fixture.GetRoot() / "scratch",
                              fs::MountFlags::kNone,
                              {},
                              {},
                              {},
                              {}}));
  REQUIRE(file_system->Link("scratch:", "\\Device\\Scratch"));
  REQUIRE(StateOf(runtime).LoadXEXImage("scratch:\\default.xex"));
}

}  // namespace

REX_TEST_CASE("XamGetExecutionId writes the guest address of the execution info", "[kernel][xex]") {
  const auto spec = ExecutableSpec();
  rex::test::KernelFixture fixture(
      [&](const std::filesystem::path& root) { WriteExecutable(root, spec); });
  LoadExecutable(fixture);
  u32 header_start = 0;
  u32 header_end = 0;
  {
    rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
    auto module = runtime.GetObjectTable().Get<ModuleObject>(
        runtime.GetModuleRegistry().GetExecutable().value_or(0));
    REQUIRE(module);
    header_start = module->user.guest_xex_header;
    header_end =
        header_start + static_cast<u32>(module->GetXEX()->GetImage().GetHeaderBytes().size());
  }
  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const u32 info_ptr = c.Alloc(4);
    c.Store32(info_ptr, 0xDEADBEEF);
    CHECK(c.XAM("XamGetExecutionId", {info_ptr}) == 0);
    const u32 info = c.Load32(info_ptr);
    CHECK(info >= header_start);
    CHECK(info + 0x18 <= header_end);
    if (info >= header_start && info + 0x18 <= header_end) {
      CHECK(c.Load32(info + 0xC) == spec.title_id);
    }
  });
}

REX_TEST_CASE("XamGetExecutionId writes 0 and fails when the executable has no execution info",
              "[kernel][xex]") {
  auto spec = ExecutableSpec();
  spec.execution_info = false;
  rex::test::KernelFixture fixture(
      [&](const std::filesystem::path& root) { WriteExecutable(root, spec); });
  LoadExecutable(fixture);
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    const u32 info_ptr = c.Alloc(4);
    c.Store32(info_ptr, 0xDEADBEEF);
    CHECK(c.XAM("XamGetExecutionId", {info_ptr}) == rex::kernel::X_STATUS_NOT_FOUND);
    CHECK(c.Load32(info_ptr) == 0);
  });
}

REX_TEST_CASE("XamGetExecutionId writes 0 and fails without an executable module",
              "[kernel][xex]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    const u32 info_ptr = c.Alloc(4);
    c.Store32(info_ptr, 0xDEADBEEF);
    CHECK(c.XAM("XamGetExecutionId", {info_ptr}) == rex::kernel::X_STATUS_NOT_FOUND);
    CHECK(c.Load32(info_ptr) == 0);
  });
}

REX_TEST_CASE("A title workspace size header gives the title workspace that size",
              "[kernel][xex][workspace]") {
  auto spec = ExecutableSpec();
  spec.workspace_size = 0x100000;
  rex::test::KernelFixture fixture(
      [&](const std::filesystem::path& root) { WriteExecutable(root, spec); });
  LoadExecutable(fixture);
  const u32 expected = rex::kernel::WorkspaceHeap::ResolveSize(spec.workspace_size);
  CHECK(expected != rex::kernel::WorkspaceHeap::ResolveSize(0));
  CHECK(StateOf(fixture.GetRuntime()).GetWorkspace().GetSize() == expected);
}

REX_TEST_CASE("XamAlloc allocates from the workspace a title workspace size header replaced",
              "[kernel][xex][workspace]") {
  auto spec = ExecutableSpec();
  spec.workspace_size = 0x100000;
  rex::test::KernelFixture fixture(
      [&](const std::filesystem::path& root) { WriteExecutable(root, spec); });
  LoadExecutable(fixture);
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    auto& workspace = StateOf(c.GetRuntime()).GetWorkspace();
    const u32 before = workspace.GetAllocated();
    const u32 out = c.Alloc(4);
    CHECK(c.XAM("XamAlloc", {0x10000000, 0x1000, out}) == 0);
    CHECK(workspace.GetAllocated() == before + 0x1000);
    c.XAM("XamFree", {c.Load32(out)});
    CHECK(workspace.GetAllocated() == before);
  });
}
