/*
 * Copyright 2026 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <chrono>

// Ends the process when shutdown takes too long.
//
// A stop request ends the main loop, and the destructors then join the engine's
// threads and wait for the GPU. Those waits have no limit of their own, so a
// thread that never returns -- blocked in a graphics driver, or in a plugin --
// would keep the process, and with it the display, until somebody sends
// SIGKILL.
//
// The guard is a thread that sleeps until Arm() and then allows teardown the
// limit given to Start(). When that runs out it logs an error and leaves with
// std::quick_exit(EXIT_FAILURE): no destructor and no atexit handler runs, as
// those are what may be stuck. State that outlives the process, such as the
// console's keyboard mode, is put back by std::at_quick_exit handlers.
namespace shutdown_guard {

inline constexpr std::chrono::milliseconds kDefaultLimit{10'000};

// The limit from IVI_SHUTDOWN_TIMEOUT_MS: kDefaultLimit when it is unset or not
// a number of milliseconds up to an hour, 0 for no limit.
std::chrono::milliseconds LimitFromEnv();

// Start the thread. Call once, before anything can call Arm(). A limit of 0
// starts nothing, and Arm() then does nothing.
void Start(std::chrono::milliseconds limit);

// Shutdown begins now. Async-signal-safe. Later calls do not extend the limit.
void Arm();

// The destructors are done and only exit handlers are left. They are covered as
// well, but the guard no longer logs, since the logger may be gone, and leaves
// with _exit(), since quick_exit() may wait for an exit() in progress.
void TeardownDone();

// A stalled scanout fence makes normal compositor teardown unsafe.
[[noreturn]] void ExitOnFlipStall();

}  // namespace shutdown_guard
