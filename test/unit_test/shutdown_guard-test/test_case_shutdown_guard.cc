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

// A stop request must end the process even if the teardown never returns.
//
// Seen with drm-kms-vulkan: the raster thread stayed in vkDeviceWaitIdle and
// Engine::Shutdown waited for it, so SIGTERM had no effect and the display
// stayed taken until SIGKILL.

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <string_view>
#include <thread>

#include <unistd.h>

#include <gtest/gtest.h>

#include "shutdown_flag.h"
#include "shutdown_guard.h"

namespace {

using std::chrono::milliseconds;
using std::chrono::steady_clock;

constexpr milliseconds kLimit{200};
constexpr const char* kMessage = "shutdown did not finish in time";

[[noreturn]] void StayStuck() {
  for (;;) {
    pause();
  }
}

void Say(const std::string_view text) {
  const ssize_t n = write(STDERR_FILENO, text.data(), text.size());
  (void)n;
}

class ShutdownGuard : public ::testing::Test {
 protected:
  void SetUp() override {
    // The guard is a thread, so the child starts over instead of forking here.
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    unsetenv("IVI_SHUTDOWN_TIMEOUT_MS");
  }
};

using ShutdownGuardDeathTest = ShutdownGuard;

TEST_F(ShutdownGuardDeathTest, FlipStallRunsQuickExitHandlers) {
  EXPECT_EXIT(
      {
        std::at_quick_exit([] { Say("console restored"); });
        shutdown_guard::ExitOnFlipStall();
      },
      ::testing::ExitedWithCode(EXIT_FAILURE), "console restored");
}

TEST_F(ShutdownGuardDeathTest, SignalEndsAStuckTeardown) {
  EXPECT_EXIT(
      {
        shutdown_guard::Start(kLimit);
        std::signal(SIGTERM, [](int) { RequestShutdown(); });
        raise(SIGTERM);
        StayStuck();
      },
      ::testing::ExitedWithCode(EXIT_FAILURE), kMessage);
}

TEST_F(ShutdownGuardDeathTest, RunsQuickExitHandlersOnly) {
  EXPECT_EXIT(
      {
        std::at_quick_exit([] { Say("console restored\n"); });
        std::atexit([] {
          Say("atexit ran\n");
          _exit(3);
        });
        shutdown_guard::Start(kLimit);
        shutdown_guard::Arm();
        StayStuck();
      },
      ::testing::ExitedWithCode(EXIT_FAILURE), "console restored");
}

TEST_F(ShutdownGuardDeathTest, StuckExitHandlerIsCovered) {
  EXPECT_EXIT(
      {
        std::atexit([] { StayStuck(); });
        shutdown_guard::Start(kLimit);
        shutdown_guard::Arm();
        shutdown_guard::TeardownDone();
        std::exit(0);
      },
      ::testing::ExitedWithCode(EXIT_FAILURE), kMessage);
}

// A handler that needs a lock the stuck thread holds must not save the process.
TEST_F(ShutdownGuardDeathTest, StuckQuickExitHandlerIsCovered) {
  EXPECT_EXIT(
      {
        std::at_quick_exit([] { StayStuck(); });
        shutdown_guard::Start(kLimit);
        shutdown_guard::Arm();
        StayStuck();
      },
      ::testing::KilledBySignal(SIGALRM), kMessage);
}

TEST_F(ShutdownGuardDeathTest, DoesNothingUntilArmed) {
  EXPECT_EXIT(
      {
        shutdown_guard::Start(kLimit);
        std::this_thread::sleep_for(4 * kLimit);
        _exit(7);
      },
      ::testing::ExitedWithCode(7), "");
}

TEST_F(ShutdownGuardDeathTest, TeardownInTimeKeepsItsExitCode) {
  EXPECT_EXIT(
      {
        shutdown_guard::Start(milliseconds(5000));
        shutdown_guard::Arm();
        shutdown_guard::TeardownDone();
        std::exit(0);
      },
      ::testing::ExitedWithCode(0), "");
}

TEST_F(ShutdownGuardDeathTest, NoLimitNeverLeaves) {
  EXPECT_EXIT(
      {
        shutdown_guard::Start(milliseconds::zero());
        shutdown_guard::Arm();
        std::this_thread::sleep_for(4 * kLimit);
        _exit(7);
      },
      ::testing::ExitedWithCode(7), "");
}

// A user who sends SIGTERM again and again must not push the end away.
TEST_F(ShutdownGuardDeathTest, ArmingAgainDoesNotExtendTheLimit) {
  EXPECT_EXIT(
      {
        shutdown_guard::Start(kLimit);
        const auto end = steady_clock::now() + milliseconds(5000);
        while (steady_clock::now() < end) {
          shutdown_guard::Arm();
          std::this_thread::sleep_for(milliseconds(20));
        }
        _exit(7);
      },
      ::testing::ExitedWithCode(EXIT_FAILURE), kMessage);
}

TEST_F(ShutdownGuard, LimitComesFromTheEnvironment) {
  const auto limit = [](const char* text) {
    setenv("IVI_SHUTDOWN_TIMEOUT_MS", text, 1);
    return shutdown_guard::LimitFromEnv();
  };
  EXPECT_EQ(shutdown_guard::LimitFromEnv(), shutdown_guard::kDefaultLimit);
  EXPECT_EQ(limit("2500"), milliseconds(2500));
  EXPECT_EQ(limit("0"), milliseconds::zero());
  EXPECT_EQ(limit("3600000"), milliseconds(3'600'000));
  for (const char* bad :
       {"", "-1", "3600001", "5s", "ten", " 5", "99999999999999999999999"}) {
    EXPECT_EQ(limit(bad), shutdown_guard::kDefaultLimit) << bad;
  }
  unsetenv("IVI_SHUTDOWN_TIMEOUT_MS");
}

}  // namespace
