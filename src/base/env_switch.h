/**
 * @file        base/env_switch.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdlib>
#include <string_view>

namespace rex {

/**
 * Reads a kill switch from the environment. A caller on a repeated path keeps the result.
 *
 * @param name The name of the variable.
 * @return False when the variable is "0", true for any other value or none.
 */
inline bool ReadEnvSwitch(const char* name) {
  const char* value = std::getenv(name);
  return !(value && std::string_view(value) == "0");
}

}  // namespace rex
