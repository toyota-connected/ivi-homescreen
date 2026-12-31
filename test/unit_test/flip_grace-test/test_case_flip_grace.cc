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

#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>

#include "backend/common/flip_grace.h"
#include "backend/common/stall_detector.h"
#include "gtest/gtest.h"

// A frame that took the GPU longer than the flip timeout is shown on the next
// vblank: its flip is not late the moment its fence signals.
TEST(FlipGrace, AFlipIsLateOnlyLongAfterTheGpuIsDone) {
  using std::chrono::milliseconds;
  constexpr auto kTimeout = milliseconds(100);
  constexpr uint64_t kMs = 1'000'000;
  const auto left = [&](const uint64_t signaled, const uint64_t now) {
    return FlipGraceAfterSignal(signaled * kMs, now * kMs, kTimeout);
  };
  EXPECT_EQ(left(500, 500), kTimeout);
  EXPECT_EQ(left(500, 517), milliseconds(83));
  EXPECT_EQ(left(500, 600), milliseconds(0));
  EXPECT_EQ(left(500, 900), milliseconds(0));
  EXPECT_EQ(left(501, 500), kTimeout);
  // Not known: give up as before.
  EXPECT_EQ(left(0, 500), milliseconds(0));
}

// poll() tells a fence that has yet to signal from one that has, and an empty
// pipe looks to it like the first.
TEST(FlipGrace, AFrameStillBeingDrawnGetsTheWholeTimeoutAgain) {
  constexpr std::chrono::milliseconds kTimeout{100};
  std::array<int, 2> fds{};
  ASSERT_EQ(::pipe(fds.data()), 0);
  EXPECT_EQ(FlipGraceLeft(fds[0], 1, kTimeout), kTimeout);
  // Readable, but no time to go by: give up as before.
  ASSERT_EQ(::write(fds[1], "x", 1), 1);
  EXPECT_EQ(FlipGraceLeft(fds[0], 1, kTimeout), std::chrono::nanoseconds(0));
  ::close(fds[0]);
  ::close(fds[1]);
}

TEST(FlipGrace, AFrameWithoutAFenceGetsNone) {
  EXPECT_EQ(FlipGraceLeft(-1, 1, std::chrono::milliseconds(100)),
            std::chrono::nanoseconds(0));
}

TEST(FlipGrace, UnsignaledFenceCannotRenewWaitForever) {
  using namespace std::chrono_literals;
  using Result = FlipWaitBudget::Result;
  std::array<int, 2> fds{};
  ASSERT_EQ(::pipe(fds.data()), 0);
  const FlipWaitBudget::Clock::time_point start{};
  const FlipWaitBudget budget(start);
  auto deadline = start + 100ms;
  for (int attempt = 1; attempt < 50; ++attempt) {
    const auto now = deadline;
    ASSERT_EQ(budget.Extend(now, FlipGraceLeft(fds[0], 1, 100ms), deadline),
              Result::kWait);
    EXPECT_EQ(deadline, now + 100ms);
  }
  EXPECT_EQ(deadline, start + 5s);
  EXPECT_EQ(budget.Extend(deadline, FlipGraceLeft(fds[0], 1, 100ms), deadline),
            Result::kStalled);
  ::close(fds[0]);
  ::close(fds[1]);
}

TEST(FlipGrace, GraceIsClampedAndLostEventsRemainDistinct) {
  using namespace std::chrono_literals;
  using Result = FlipWaitBudget::Result;
  const FlipWaitBudget::Clock::time_point start{};
  const FlipWaitBudget budget(start);
  auto deadline = start + 4970ms;
  EXPECT_EQ(budget.Extend(deadline, 90ms, deadline), Result::kWait);
  EXPECT_EQ(deadline, start + 5s);
  EXPECT_EQ(budget.Extend(deadline, 0ms, deadline), Result::kGraceExpired);
}

// With one frame in flight the present path waits for nothing: the frame's
// request is parked for the flip. The detector is what ends a GPU that never
// finishes, and it must not take that for a lost flip event.
TEST(StallDetector, AGpuThatNeverFinishesIsReportedNotRecovered) {
  using namespace std::chrono_literals;
  class Provider : public ivi::IVsyncProvider {
  } vsync;
  const std::atomic<bool> paused{false};
  bool drawing = true;
  int cleared = 0;
  int stalled = 0;
  StallDetector detector(
      vsync, paused, [&] { return ++cleared > 0; }, "test",
      [&] { return drawing; }, [&] { ++stalled; });
  const StallDetector::Clock::time_point start{};
  for (int s = 0; s < 5; ++s) {
    detector.Tick(start + std::chrono::seconds(s));
  }
  EXPECT_EQ(stalled, 0);
  detector.Tick(start + 5s);
  EXPECT_EQ(stalled, 1);
  EXPECT_EQ(cleared, 0);
}

// Slow is not stalled: a flip, or a GPU seen idle, starts the time again.
TEST(StallDetector, AGpuThatFinishesFramesIsNotStalled) {
  using namespace std::chrono_literals;
  class Provider : public ivi::IVsyncProvider {
  } vsync;
  std::atomic<bool> paused{false};
  bool drawing = true;
  int stalled = 0;
  StallDetector detector(
      vsync, paused, [] { return true; }, "test", [&] { return drawing; },
      [&] { ++stalled; });
  const StallDetector::Clock::time_point start{};
  for (int s = 0; s < 20; ++s) {
    if (s % 4 == 0) {
      detector.NoteFlip();
    }
    detector.Tick(start + std::chrono::seconds(s));
  }
  EXPECT_EQ(stalled, 0);

  detector.NoteFlip();
  detector.Tick(start + 20s);
  drawing = false;
  detector.Tick(start + 24s);
  drawing = true;
  detector.Tick(start + 25s);
  detector.Tick(start + 29s);
  EXPECT_EQ(stalled, 0);

  // Nor does time away from the session count.
  paused = true;
  detector.Tick(start + 31s);
  paused = false;
  detector.Tick(start + 40s);
  EXPECT_EQ(stalled, 0);
}
