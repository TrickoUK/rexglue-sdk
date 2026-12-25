/**
 * @file        tests/test_dxc.h
 * @brief       The dxc executable of the tests that compile HLSL
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <utility>

#include <rex/platform/process.h>
#include <rex/string/text.h>

#include "rex_test.h"
#include "shadergen/dxc_tool.h"

namespace rex::test {

/**
 * Finds the dxc executable a test compiles with. The folder comes from the environment variable
 * REXGLUE_TEST_DXC_DIRECTORY, else from the CMake variable of that name. Without either, the search
 * is the one of a shader build (`VULKAN_SDK`, then the path).
 *
 * A machine without dxc skips the test and lists the places searched. A folder that is set and has
 * no working dxc fails it.
 */
inline rexglue::cli::DxcTool FindTestDxc() {
  std::filesystem::path directory;
  if (const auto set = rex::platform::GetEnvironmentValue("REXGLUE_TEST_DXC_DIRECTORY");
      set && !set->empty()) {
    directory = rex::string::to_path(*set);
  } else {
    directory = rex::string::to_path(REXGLUE_TEST_DXC_DIRECTORY);
  }
  if (!directory.empty()) {
    directory = std::filesystem::absolute(directory / "x").parent_path();
  }
  auto tool = rexglue::cli::FindDxc(directory);
  if (!directory.empty() && (!tool || tool->executable.parent_path() != directory)) {
    FAIL("REXGLUE_TEST_DXC_DIRECTORY has no working dxc: " << rex::string::PathToUTF8(directory));
  }
  if (!tool) {
    SKIP("this test needs dxc, set REXGLUE_TEST_DXC_DIRECTORY to its folder; "
         << tool.error().message);
  }
  return std::move(*tool);
}

}  // namespace rex::test
