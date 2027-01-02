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

// Leaving a frame out to stop running a frame behind: only where frames fit in
// a refresh, and less and less often.

#include <gtest/gtest.h>

#include "backend/common/late_frame_catch_up.h"

namespace {

constexpr uint64_t kPeriod = 16'666'667;
constexpr uint64_t kQuick = kPeriod / 3;
constexpr uint64_t kJustFits = kPeriod * 9 / 10;

// Frames until one is left out, or 0 if none is in @p most.
uint32_t FramesToSkip(LateFrameCatchUp& c, const uint32_t most) {
  for (uint32_t i = 1; i <= most; ++i) {
    if (c.OnFrame(/*behind=*/true, kQuick, kPeriod)) {
      return i;
    }
  }
  return 0;
}

}  // namespace

TEST(LateFrameCatchUp, QuickFramesThatStayBehindLeaveOneOut) {
  LateFrameCatchUp c;
  EXPECT_EQ(FramesToSkip(c, 100), LateFrameCatchUp::kFewest);
}

TEST(LateFrameCatchUp, FramesInStepLeaveNoneOut) {
  LateFrameCatchUp c;
  for (int i = 0; i < 5000; ++i) {
    ASSERT_FALSE(c.OnFrame(/*behind=*/false, kQuick, kPeriod)) << i;
  }
}

TEST(LateFrameCatchUp, FramesThatOnlyJustFitStayBehind) {
  LateFrameCatchUp c;
  for (int i = 0; i < 5000; ++i) {
    ASSERT_FALSE(c.OnFrame(/*behind=*/true, kJustFits, kPeriod)) << i;
  }
}

TEST(LateFrameCatchUp, ATimeNotKnownLeavesNoneOut) {
  LateFrameCatchUp c;
  for (int i = 0; i < 5000; ++i) {
    ASSERT_FALSE(c.OnFrame(/*behind=*/true, 0, kPeriod)) << i;
  }
}

TEST(LateFrameCatchUp, OneSlowFrameStartsTheCountAgain) {
  LateFrameCatchUp c;
  ASSERT_EQ(FramesToSkip(c, LateFrameCatchUp::kFewest - 1), 0U);
  EXPECT_FALSE(c.OnFrame(/*behind=*/true, kJustFits, kPeriod));
  EXPECT_EQ(FramesToSkip(c, 100), LateFrameCatchUp::kFewest);
}

TEST(LateFrameCatchUp, EachTimeTakesTwiceAsLongUpToTheMost) {
  LateFrameCatchUp c;
  uint32_t want = LateFrameCatchUp::kFewest;
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(FramesToSkip(c, 5000), want) << i;
    want = std::min(want * 2, LateFrameCatchUp::kMost);
  }
}

TEST(LateFrameCatchUp, KeepingInStepBringsTheFirstWaitBack) {
  LateFrameCatchUp c;
  ASSERT_NE(FramesToSkip(c, 5000), 0U);
  ASSERT_NE(FramesToSkip(c, 5000), 0U);
  for (uint32_t i = 0; i < LateFrameCatchUp::kMost; ++i) {
    ASSERT_FALSE(c.OnFrame(/*behind=*/false, kQuick, kPeriod));
  }
  EXPECT_EQ(FramesToSkip(c, 5000), LateFrameCatchUp::kFewest);
}

TEST(LateFrameCatchUp, FramesThatDoNotFitAreTimedNowAndThen) {
  LateFrameCatchUp c;
  for (uint32_t i = 0; i < LateFrameCatchUp::kGiveUp; ++i) {
    ASSERT_TRUE(c.WantsTime()) << i;
    c.OnFrame(/*behind=*/true, kJustFits, kPeriod);
  }
  uint32_t timed = 0;
  for (uint32_t i = 0; i < LateFrameCatchUp::kProbe * 10; ++i) {
    const bool time = c.WantsTime();
    timed += time ? 1 : 0;
    c.OnFrame(/*behind=*/true, time ? kJustFits : 0, kPeriod);
  }
  EXPECT_EQ(timed, 10U);
}

TEST(LateFrameCatchUp, FramesThatFitAgainAreCaughtUpWith) {
  LateFrameCatchUp c;
  for (int i = 0; i < 5000; ++i) {
    c.OnFrame(/*behind=*/true, c.WantsTime() ? kJustFits : 0, kPeriod);
  }
  uint32_t frames = 0;
  bool left_out = false;
  while (!left_out && frames < 1000) {
    ++frames;
    left_out = c.OnFrame(/*behind=*/true, c.WantsTime() ? kQuick : 0, kPeriod);
  }
  EXPECT_TRUE(left_out);
  EXPECT_LE(frames, LateFrameCatchUp::kProbe + LateFrameCatchUp::kFewest);
}

TEST(LateFrameCatchUp, FramesInStepHaveTheNextOnesTimedAgain) {
  LateFrameCatchUp c;
  for (int i = 0; i < 5000; ++i) {
    c.OnFrame(/*behind=*/true, 0, kPeriod);
  }
  c.OnFrame(/*behind=*/false, 0, kPeriod);
  for (uint32_t i = 0; i < LateFrameCatchUp::kGiveUp; ++i) {
    ASSERT_TRUE(c.WantsTime()) << i;
    c.OnFrame(/*behind=*/true, 0, kPeriod);
  }
}

// The composite waited from 5 to 16 ms for the frame ahead.
TEST(DrawnAroundWait, LeavesTheWaitOut) {
  // Scene done during the wait, composite 1 ms after it.
  EXPECT_EQ(DrawnAroundWaitNs(1, 5'000'001, 8'000'001, 16'000'000, 17'000'000),
            9'000'000U);
}

TEST(DrawnAroundWait, CountsASceneStillDrawnAfterTheWait) {
  EXPECT_EQ(DrawnAroundWaitNs(1, 5'000'001, 20'000'001, 16'000'000, 21'000'001),
            21'000'000U);
}

TEST(DrawnAroundWait, CountsTheCpuWhenTheGpuIsDoneFirst) {
  EXPECT_EQ(DrawnAroundWaitNs(1, 5'000'001, 4'000'000, 16'000'000, 17'000'000),
            6'000'000U);
}

TEST(DrawnAroundWait, IsNotKnownWithoutTheFences) {
  EXPECT_EQ(DrawnAroundWaitNs(0, 5, 6, 7, 8), 0U);
  EXPECT_EQ(DrawnAroundWaitNs(1, 5, 0, 7, 8), 0U);
  EXPECT_EQ(DrawnAroundWaitNs(1, 5, 6, 7, 0), 0U);
}
