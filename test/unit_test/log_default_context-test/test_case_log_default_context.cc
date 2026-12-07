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

// ihs::log::default_context() before, across and after logging start, from
// several threads at once.
//
// gtest_main's main() is used on purpose: it never starts logging, so the
// first case really does run before ihs_log_start(). One binary, one ordered
// case, because start and stop are process-wide.

#include <atomic>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "logging/logging.h"

namespace {

constexpr int kThreads = 8;
constexpr int kLinesEach = 2000;

// Every thread logs through the default context, and reports whether it ever
// saw the context valid.
int ThreadsThatSawAValidContext() {
  std::atomic<int> saw{0};
  std::atomic<bool> go{false};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&saw, &go, t] {
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      bool valid = false;
      for (int i = 0; i < kLinesEach; ++i) {
        ihs::log::debug("default-context test: thread {} line {}", t, i);
        valid = valid || ihs::log::default_context().is_valid();
      }
      if (valid) {
        saw.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  go.store(true, std::memory_order_release);
  for (auto& th : threads) {
    th.join();
  }
  return saw.load();
}

}  // namespace

// Before start the context is invalid and lines are dropped; the threads all
// retry the open at once, which is the access a sanitizer build checks. After
// start the same call sites recover without being told to, on every thread.
TEST(LogDefaultContext, RecoversOnEveryThreadOnceLoggingStarts) {
  EXPECT_FALSE(ihs::log::default_context().is_valid())
      << "logging was already started; this case has to run first";
  EXPECT_EQ(ThreadsThatSawAValidContext(), 0);

  IHS_LOGGING_START("TEST", "default context test");
  const IhsLogContext first = ihs::log::default_context();
  ASSERT_TRUE(first.is_valid())
      << "the invalid handle from before start was cached";
  EXPECT_EQ(ThreadsThatSawAValidContext(), kThreads);
  // One context, whoever opened it.
  EXPECT_EQ(ihs::log::default_context().index(), first.index());
  IHS_LOGGING_STOP();
}
