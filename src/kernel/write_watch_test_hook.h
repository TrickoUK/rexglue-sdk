/**
 * @file        kernel/write_watch_test_hook.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstddef>

namespace rex::kernel {

/**
 * Called instead of the host protection change that makes watched pages read only.
 *
 * @return False to act as a refused change (as mprotect at vm.max_map_count).
 */
using WatchProtectHook = bool (*)(void* base, size_t length);

/**
 * Replaces the protection change the physical write watch uses to watch pages, for tests only.
 * It is in release builds too (the tests link the shipped kernel objects); this header is not
 * installed, and nothing but the unit tests may call it.
 *
 * @param hook The hook, or nullptr for the host's.
 */
void SetWatchProtectHookForTest(WatchProtectHook hook);

}  // namespace rex::kernel
