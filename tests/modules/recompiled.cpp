/**
 * @file        tests/modules/recompiled.cpp
 * @brief       Recompiled library with one function, built once per image the tests load
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <cstdlib>
#include <string>

#include <rex/types.h>
#include <rex/ppc/image.h>
#include <rex/platform.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/kernel/function_dispatcher.h>

namespace {

constexpr rex::u32 kImageBase = REX_TEST_IMAGE_BASE;
constexpr rex::u32 kImageSize = 0x10000;
constexpr rex::u32 kFunctionAddress = kImageBase + 0x100;

constexpr std::array<rex::u8, 0x14> MakeDigest(rex::u8 first) noexcept {
  std::array<rex::u8, 0x14> digest{};
  if (first != 0) {
    for (size_t i = 0; i < digest.size(); ++i) {
      digest[i] = static_cast<rex::u8>(first + i);
    }
  }
  return digest;
}

// Counts the loads of the library in REX_TEST_RECOMPILED_LOADS, when a test has set it: the
// environment outlives the mapping, so a library closed and loaded again counts twice.
struct LoadCounter {
  LoadCounter() {
    const char* count = std::getenv("REX_TEST_RECOMPILED_LOADS");
    if (count == nullptr) {
      return;
    }
    const std::string next = std::to_string(std::atoi(count) + 1);
#ifdef _WIN32
    _putenv_s("REX_TEST_RECOMPILED_LOADS", next.c_str());
#else
    setenv("REX_TEST_RECOMPILED_LOADS", next.c_str(), 1);
#endif
  }
};
const LoadCounter kLoadCounter;

void Function(PPCContext& ctx, rex::u8*) {
  ctx.r3.u64 = REX_TEST_RESULT;
}

const rex::ppc::PPCImage kImageInfo = {
    .code_base = kImageBase,
    .code_size = kImageSize,
    .image_base = kImageBase,
    .image_size = kImageSize,
    .func_mappings = nullptr,
    .section_digest = MakeDigest(REX_TEST_DIGEST_FIRST),
};

}  // namespace

extern "C" REX_DETAIL_EXPORT void ReXRegisterModule(rex::kernel::IFunctionRegistrar* registrar) {
  registrar->SetFunction(kFunctionAddress, Function);
}

extern "C" REX_DETAIL_EXPORT const rex::ppc::PPCImage* ReXGetModuleImage() {
  return &kImageInfo;
}
