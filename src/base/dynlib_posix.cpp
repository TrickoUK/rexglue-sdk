#include <rex/platform.h>
#include <rex/platform/dynlib.h>

static_assert(REX_PLATFORM_LINUX || REX_PLATFORM_MAC, "This file is POSIX-only");

#include <dlfcn.h>
#include <link.h>

#include <string>
#include <vector>

#include <rex/platform/process.h>

namespace rex::platform {

DynamicLibrary::~DynamicLibrary() {
  Close();
}

DynamicLibrary::DynamicLibrary(DynamicLibrary&& other) noexcept
    : handle_(other.handle_), last_error_(std::move(other.last_error_)) {
  other.handle_ = nullptr;
}

DynamicLibrary& DynamicLibrary::operator=(DynamicLibrary&& other) noexcept {
  if (this != &other) {
    Close();
    handle_ = other.handle_;
    last_error_ = std::move(other.last_error_);
    other.handle_ = nullptr;
  }
  return *this;
}

bool DynamicLibrary::Load(const std::filesystem::path& path, SymbolResolution mode) {
  Close();
  int flags = (mode == SymbolResolution::kImmediate) ? RTLD_NOW : RTLD_LAZY;
  handle_ = dlopen(path.c_str(), flags);
  if (!handle_) {
    const char* text = dlerror();
    last_error_ = text ? text : "unknown dlopen failure";
    return false;
  }
  last_error_.clear();
  return true;
}

bool DynamicLibrary::Attach(const std::filesystem::path& path) {
  Close();
  handle_ = dlopen(path.c_str(), RTLD_LAZY | RTLD_NOLOAD);
  if (!handle_) {
    const char* text = dlerror();
    last_error_ = text ? text : "unknown dlopen failure";
    return false;
  }
  last_error_.clear();
  return true;
}

void DynamicLibrary::Close() {
  if (handle_) {
    dlclose(handle_);
    handle_ = nullptr;
  }
}

void* DynamicLibrary::GetRawSymbol(const char* name) const {
  if (!handle_)
    return nullptr;
  return dlsym(handle_, name);
}

u32 PinLoadedLibraries() {
  // dlopen must not run inside dl_iterate_phdr (it holds the loader lock), so collect first.
  std::vector<std::string> names;
  dl_iterate_phdr(
      [](dl_phdr_info* info, size_t, void* data) {
        const char* name = info->dlpi_name;
        if (name && name[0] == '/') {  // Skips the executable ("") and the vDSO.
          static_cast<std::vector<std::string>*>(data)->emplace_back(name);
        }
        return 0;
      },
      &names);
  u32 pinned = 0;
  for (const std::string& name : names) {
    // RTLD_NOLOAD only finds a mapped library; RTLD_NODELETE stays on it after this handle closes.
    if (void* handle = dlopen(name.c_str(), RTLD_LAZY | RTLD_NOLOAD | RTLD_NODELETE)) {
      dlclose(handle);
      ++pinned;
    }
  }
  return pinned;
}

}  // namespace rex::platform
