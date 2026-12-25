/**
 * @file        app/exit.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string_view>

#include <rex/exit_code.h>
#include <rex/platform.h>

namespace rex::app {

/**
 * Ends the process now: logs the reason, flushes the log and calls std::_Exit, so no hook, module
 * teardown or destructor runs. For a failure no teardown can follow, such as a lost graphics
 * device with a thread that never returns. Works from any thread and waits for no other one.
 *
 * @param reason Why the teardown is skipped, for the log.
 * @param code The exit code of the process.
 */
[[noreturn]] REX_APP_API void ExitWithoutTeardown(std::string_view reason, ExitCode code);

}  // namespace rex::app
