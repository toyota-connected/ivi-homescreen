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

#include "backend/common/frame_queue_governor.h"

#include <gtest/gtest.h>

namespace {

constexpr uint64_t kPeriod = 16'666'667;
constexpr uint64_t kSecond = 1'000'000'000;

// An app on a display: a frame takes one time with the queue and another
// without.
struct Sim {
  FrameQueueGovernor governor{kPeriod};
  uint64_t now{kSecond};
  uint64_t with{kPeriod};
  uint64_t without{kPeriod};
  bool held{true};
  bool plain{true};
  int trials{0};
  uint64_t on_ns{0};

  void Run(const uint64_t for_ns) {
    for (const uint64_t end = now + for_ns; now < end;) {
      const bool was = governor.trying();
      const uint64_t step = governor.on() ? with : without;
      now += step;
      on_ns += governor.on() ? step : 0;
      governor.OnPresent(now, plain, held);
      trials += !was && governor.trying() ? 1 : 0;
    }
  }
};

TEST(FrameQueueGovernor, ASceneThatKeepsUpIsNeverQueued) {
  Sim sim;
  sim.Run(60 * kSecond);
  EXPECT_EQ(sim.trials, 0);
  EXPECT_FALSE(sim.governor.on());
}

TEST(FrameQueueGovernor, AGainIsKept) {
  Sim sim;
  sim.without = 2 * kPeriod;
  sim.with = kPeriod * 4 / 3;
  sim.Run(6 * kSecond);
  EXPECT_TRUE(sim.governor.on());
  EXPECT_FALSE(sim.governor.trying());
  sim.Run(120 * kSecond);
  EXPECT_TRUE(sim.governor.on());
  EXPECT_EQ(sim.trials, 1);
}

TEST(FrameQueueGovernor, NoGainIsTriedLessAndLessOften) {
  Sim sim;
  sim.without = 2 * kPeriod;
  sim.with = 2 * kPeriod * 97 / 100;
  sim.Run(5 * kSecond);
  EXPECT_EQ(sim.trials, 1);
  EXPECT_FALSE(sim.governor.on());
  sim.Run(295 * kSecond);
  EXPECT_LE(sim.trials, 10);
  EXPECT_GE(sim.trials, 5);
  EXPECT_LT(sim.on_ns, 20 * kSecond);
}

// Its first frames are slow, whatever the queue does.
TEST(FrameQueueGovernor, AStartIsNoMeasure) {
  Sim sim;
  sim.without = 3 * kPeriod;
  sim.with = 3 * kPeriod;
  sim.Run(kSecond * 5 / 2);
  sim.without = 2 * kPeriod;
  sim.with = 2 * kPeriod;
  sim.Run(10 * kSecond);
  EXPECT_FALSE(sim.governor.on() && !sim.governor.trying());
}

// Frames came faster during the trial for another reason: the clocks went up.
TEST(FrameQueueGovernor, AGainThatStaysWithoutTheQueueIsNotTheQueues) {
  Sim sim;
  sim.without = 2 * kPeriod;
  sim.with = 2 * kPeriod * 85 / 100;
  while (!sim.governor.trying()) {
    ASSERT_LT(sim.now, 10 * kSecond);
    sim.Run(kPeriod);
  }
  sim.without = sim.with;
  sim.Run(120 * kSecond);
  EXPECT_FALSE(sim.governor.on() && !sim.governor.trying());
  EXPECT_LT(sim.on_ns, 12 * kSecond);
}

TEST(FrameQueueGovernor, AnAppWithALowerRateOfItsOwnIsLeftAlone) {
  Sim sim;
  sim.without = 2 * kPeriod;
  sim.held = false;
  sim.Run(60 * kSecond);
  EXPECT_EQ(sim.trials, 0);
}

TEST(FrameQueueGovernor, AFrameTheQueueCannotTakeIsNotCounted) {
  Sim sim;
  sim.without = 2 * kPeriod;
  sim.plain = false;
  sim.Run(60 * kSecond);
  EXPECT_EQ(sim.trials, 0);
}

TEST(FrameQueueGovernor, AnIdleAppIsNotSlow) {
  Sim sim;
  sim.without = FrameQueueGovernor::kIdleNs + 1;
  sim.Run(60 * kSecond);
  EXPECT_EQ(sim.trials, 0);
}

TEST(FrameQueueGovernor, AnEasySceneAfterAHardOneEndsTheQueue) {
  Sim sim;
  sim.without = 2 * kPeriod;
  sim.with = kPeriod * 4 / 3;
  sim.Run(10 * kSecond);
  ASSERT_TRUE(sim.governor.on());
  sim.without = kPeriod;
  sim.with = kPeriod;
  sim.Run(3 * kSecond);
  EXPECT_FALSE(sim.governor.on());
  sim.Run(60 * kSecond);
  EXPECT_FALSE(sim.governor.on());
  EXPECT_EQ(sim.trials, 1);
}

// Only the queue makes it keep up: it is measured without now and then, and
// that ever less often.
TEST(FrameQueueGovernor, ASceneThatKeepsUpOnlyWithTheQueueStaysQueued) {
  Sim sim;
  sim.without = 2 * kPeriod;
  sim.with = kPeriod;
  sim.Run(300 * kSecond);
  EXPECT_LE(sim.trials, 10);
  EXPECT_GT(sim.on_ns, 280 * kSecond);
}

TEST(FrameQueueGovernor, AnotherSceneIsMeasuredAgain) {
  Sim sim;
  sim.without = 2 * kPeriod;
  sim.with = kPeriod * 4 / 3;
  sim.Run(10 * kSecond);
  ASSERT_TRUE(sim.governor.on());
  sim.without = 4 * kPeriod;
  sim.with = 4 * kPeriod;
  sim.Run(15 * kSecond);
  EXPECT_FALSE(sim.governor.on());
  EXPECT_EQ(sim.trials, 1) << "one window without it is enough";
}

TEST(FrameQueueGovernor, ACalmStretchForgetsOldRefusals) {
  Sim sim;
  sim.without = 2 * kPeriod;
  sim.with = 2 * kPeriod;
  sim.Run(200 * kSecond);
  const int before = sim.trials;
  sim.without = kPeriod;
  sim.Run(70 * kSecond);
  sim.without = 2 * kPeriod;
  sim.Run(3 * kSecond);
  EXPECT_EQ(sim.trials, before + 1);
  sim.Run(8 * kSecond);
  EXPECT_EQ(sim.trials, before + 2);
}

TEST(FrameQueueGovernor, AnotherRefreshStartsOver) {
  Sim sim;
  sim.without = 2 * kPeriod;
  sim.with = kPeriod * 4 / 3;
  sim.Run(10 * kSecond);
  ASSERT_TRUE(sim.governor.on());
  sim.governor.SetPeriodNs(kPeriod);
  EXPECT_TRUE(sim.governor.on());
  sim.governor.SetPeriodNs(2 * kPeriod);
  EXPECT_FALSE(sim.governor.on());
  sim.Run(10 * kSecond);
  EXPECT_FALSE(sim.governor.on());
}

TEST(FrameQueueGovernor, WithoutARefreshItStaysOff) {
  FrameQueueGovernor governor(0);
  for (uint64_t i = 1; i < 500; ++i) {
    EXPECT_FALSE(governor.OnPresent(i * 2 * kPeriod, true, true));
  }
}

}  // namespace
