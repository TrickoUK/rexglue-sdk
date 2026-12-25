/**
 * @file        tests/unit/app/exit_test.cpp
 * @brief       rex::app::ExitWithoutTeardown, run in a child process
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/exit_code.h>
#include <rex/platform.h>

#include "crash_child_runner.h"

#if !REX_PLATFORM_WIN32
#include <sys/wait.h>
#endif

REX_TEST_CASE("ExitWithoutTeardown ends the process from any thread and runs no teardown",
              "[app][crash_report]") {
  const auto result = rex::test::RunChild("exit-without-teardown");
#if REX_PLATFORM_WIN32
  CHECK(result.status == static_cast<int>(rex::ExitCode::kUsage));
#else
  REQUIRE(WIFEXITED(result.status));
  CHECK(WEXITSTATUS(result.status) == static_cast<int>(rex::ExitCode::kUsage));
#endif
  CHECK(result.Has("made-up reason"));
  CHECK_FALSE(result.Has("teardown ran"));
}
