/**
 * @file        ppc/vector_math.cpp
 * @brief       Switches of the host vector math in rex/ppc/fpu.h
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <atomic>
#include <cstdlib>
#include <string_view>

#include <rex/ppc/fpu.h>

namespace rex::ppc::simd {

bool ReadLimitExp2Operand() {
  const char* value = std::getenv("REX_VEXPTEFP_LIMIT");
  return !(value && std::string_view(value) == "0");
}

const bool kLimitExp2Operand = ReadLimitExp2Operand();

namespace {

std::atomic<u64> g_minmax_differences{0};
std::atomic<bool> g_minmax_counted{false};

}  // namespace

void NoteMinMaxDifference(u32 lanes) noexcept {
  g_minmax_differences.fetch_add(lanes, std::memory_order_relaxed);
}

u64 GetMinMaxDifferences() noexcept {
  return g_minmax_differences.load(std::memory_order_relaxed);
}

bool StartMinMaxCount() noexcept {
  g_minmax_counted.store(true, std::memory_order_relaxed);
  return true;
}

bool IsMinMaxCounted() noexcept {
  return g_minmax_counted.load(std::memory_order_relaxed);
}

}  // namespace rex::ppc::simd
