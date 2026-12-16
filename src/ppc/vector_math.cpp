/**
 * @file        ppc/vector_math.cpp
 * @brief       Switches of the host vector math in rex/ppc/fpu.h
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdlib>
#include <string_view>

#include <rex/ppc/fpu.h>

namespace rex::ppc::simd {

bool ReadLimitExp2Operand() {
  const char* value = std::getenv("REX_VEXPTEFP_LIMIT");
  return !(value && std::string_view(value) == "0");
}

const bool kLimitExp2Operand = ReadLimitExp2Operand();

}  // namespace rex::ppc::simd
