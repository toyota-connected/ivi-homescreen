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

// FrameClock (what ihs_pv_flutter_frame_clock reads) and the vsync provider
// publishing into it.

#include <atomic>
#include <memory>
#include <thread>

#include <gtest/gtest.h>

#include "vsync/frame_clock.h"
#include "vsync/ivsync_provider.h"

namespace {

using ivi::FrameClock;
using State = FrameClock::State;

class FrameClockTest : public ::testing::Test {
 protected:
  void SetUp() override { clock().SetState(State::kNoEngine); }
  void TearDown() override { clock().SetState(State::kNoEngine); }
  static FrameClock& clock() { return FrameClock::Instance(); }
};

TEST_F(FrameClockTest, NothingIsReportedWithoutAnEngine) {
  FrameClock::Reading r;
  EXPECT_EQ(clock().Read(&r), State::kNoEngine);
  clock().Publish({1000, 16'666'667, 0, true});
  EXPECT_EQ(clock().Read(&r), State::kNoEngine) << "published with no engine";
}

TEST_F(FrameClockTest, AttachingStartsFromACleanSlate) {
  clock().SetState(State::kLive);
  clock().Publish({1000, 16'666'667, -500, true});
  clock().SetState(State::kLive);  // another source
  FrameClock::Reading r;
  ASSERT_EQ(clock().Read(&r), State::kLive);
  EXPECT_EQ(r.vblank_ns, 0u) << "the last source's vblank was kept";
  EXPECT_EQ(r.period_ns, 0u);
}

TEST_F(FrameClockTest, DetachOnlyEndsALiveSource) {
  clock().SetState(State::kLive);
  clock().Detach();
  FrameClock::Reading r;
  EXPECT_EQ(clock().Read(&r), State::kNoSource);

  // Torn down first, then the provider stops: still no engine.
  clock().SetState(State::kNoEngine);
  clock().Detach();
  EXPECT_EQ(clock().Read(&r), State::kNoEngine);
}

TEST_F(FrameClockTest, TheProviderPublishesEachVblankItDelivers) {
  clock().SetState(State::kNoSource);
  ivi::IVsyncProvider provider;
  provider.SetPeriodNs(16'683'333);
  provider.SetPaceToVblank(true);
  provider.SetPaceHandOutPhase(-2'000'000);

  provider.DeliverVsync(5'000'000'000);
  FrameClock::Reading r;
  EXPECT_EQ(clock().Read(&r), State::kNoSource) << "published unasked";

  provider.PublishFrameClock(true);
  ASSERT_EQ(clock().Read(&r), State::kLive);
  EXPECT_EQ(r.vblank_ns, 0u) << "nothing delivered since it was asked";

  provider.DeliverVsync(5'016'683'333);
  ASSERT_EQ(clock().Read(&r), State::kLive);
  EXPECT_EQ(r.vblank_ns, 5'016'683'333u);
  EXPECT_EQ(r.period_ns, 16'683'333u);
  EXPECT_EQ(r.hand_out_ns, -2'000'000);
  EXPECT_TRUE(r.paced);

  // A change shows at the next vblank, with it.
  provider.SetPaceToVblank(false);
  provider.SetPeriodNs(20'000'000);
  provider.DeliverVsync(5'036'683'333);
  ASSERT_EQ(clock().Read(&r), State::kLive);
  EXPECT_EQ(r.period_ns, 20'000'000u);
  EXPECT_FALSE(r.paced);
}

TEST_F(FrameClockTest, TheHandOutIsKeptWithinHalfAPeriod) {
  clock().SetState(State::kNoSource);
  ivi::IVsyncProvider provider;
  provider.SetPeriodNs(10'000'000);
  provider.SetPaceToVblank(true);
  provider.SetPaceHandOutPhase(9'000'000);  // more than half
  provider.PublishFrameClock(true);
  provider.DeliverVsync(1'000'000'000);
  FrameClock::Reading r;
  ASSERT_EQ(clock().Read(&r), State::kLive);
  EXPECT_EQ(r.hand_out_ns, 5'000'000);
}

TEST_F(FrameClockTest, StoppingOrDestroyingTheProviderDetaches) {
  clock().SetState(State::kNoSource);
  FrameClock::Reading r;
  {
    ivi::IVsyncProvider provider;
    provider.PublishFrameClock(true);
    provider.DeliverVsync(1'000'000'000);
    provider.Stop();
    EXPECT_EQ(clock().Read(&r), State::kNoSource);
  }
  {
    auto provider = std::make_unique<ivi::IVsyncProvider>();
    provider->PublishFrameClock(true);
    EXPECT_EQ(clock().Read(&r), State::kLive);
    provider.reset();
    EXPECT_EQ(clock().Read(&r), State::kNoSource);
  }
}

// A host installed again over the same backend resets the clock and asks the
// same provider to publish; the provider was publishing all along, and the
// clock must still come back live. FlutterView installs the host, so a caller
// installing it again over its own engine state does exactly this.
TEST_F(FrameClockTest, AskingAPublishingProviderAgainRestartsTheClock) {
  clock().SetState(State::kNoSource);
  ivi::IVsyncProvider provider;
  provider.SetPeriodNs(16'666'667);
  provider.PublishFrameClock(true);
  provider.DeliverVsync(1'000'000'000);

  clock().SetState(State::kNoSource);  // the second install
  provider.PublishFrameClock(true);
  FrameClock::Reading r;
  ASSERT_EQ(clock().Read(&r), State::kLive);
  EXPECT_EQ(r.vblank_ns, 0u) << "a vblank from before the install";
  provider.DeliverVsync(1'016'666'667);
  ASSERT_EQ(clock().Read(&r), State::kLive);
  EXPECT_EQ(r.vblank_ns, 1'016'666'667u);

  // Turning it off twice detaches once and leaves a later source alone.
  provider.PublishFrameClock(false);
  EXPECT_EQ(clock().Read(&r), State::kNoSource);
  clock().SetState(State::kLive);
  provider.PublishFrameClock(false);
  EXPECT_EQ(clock().Read(&r), State::kLive);
}

// What a reader gets is always one vblank's set, never half of one: the
// writer keeps period == vblank / 1000 and hand-out == -(vblank % 1000), and
// every consistent read must agree.
TEST_F(FrameClockTest, AReaderNeverSeesHalfAnUpdate) {
  clock().SetState(State::kLive);
  std::atomic<bool> stop{false};
  std::thread writer([&] {
    uint64_t v = 1'000'000;
    while (!stop.load(std::memory_order_relaxed)) {
      clock().Publish({v, static_cast<uint32_t>(v / 1000),
                       -static_cast<int32_t>(v % 1000), (v & 1u) != 0});
      v += 7;
    }
  });
  int consistent = 0;
  for (int i = 0; i < 200'000; ++i) {
    FrameClock::Reading r;
    if (clock().Read(&r) != State::kLive || r.vblank_ns == 0) {
      continue;
    }
    ++consistent;
    ASSERT_EQ(r.period_ns, static_cast<uint32_t>(r.vblank_ns / 1000));
    ASSERT_EQ(r.hand_out_ns, -static_cast<int32_t>(r.vblank_ns % 1000));
    ASSERT_EQ(r.paced, (r.vblank_ns & 1u) != 0);
  }
  stop.store(true);
  writer.join();
  EXPECT_GT(consistent, 0);
}

// ViewFrameClocks: each added view's display (ihs_pv_flutter_view_frame_clock,
// #966).
using ivi::ViewFrameClocks;

class ViewFrameClocksTest : public ::testing::Test {
 protected:
  void SetUp() override { clocks().Clear(); }
  void TearDown() override { clocks().Clear(); }
  static ViewFrameClocks& clocks() { return ViewFrameClocks::Instance(); }
};

TEST_F(ViewFrameClocksTest, AViewIsReportedOnceTrackedAndItsDisplayFlips) {
  ViewFrameClocks::Reading r;
  clocks().Publish(1, 1000, 16'666'667);
  EXPECT_FALSE(clocks().Read(1, &r)) << "reported a view the engine has not";

  clocks().Track(1);
  EXPECT_FALSE(clocks().Read(1, &r)) << "reported before any vblank";
  clocks().Publish(1, 2000, 8'333'333);
  ASSERT_TRUE(clocks().Read(1, &r));
  EXPECT_EQ(r.vblank_ns, 2000u);
  EXPECT_EQ(r.period_ns, 8'333'333u);
  EXPECT_FALSE(clocks().Read(2, &r)) << "another view read this one's";
}

TEST_F(ViewFrameClocksTest, View0AndEmptyReadingsAreNotKept) {
  clocks().Track(0);
  clocks().Publish(0, 1000, 16'666'667);
  ViewFrameClocks::Reading r;
  EXPECT_FALSE(clocks().Read(0, &r)) << "view 0 is the engine's clock";

  clocks().Track(1);
  clocks().Publish(1, 1000, 16'666'667);
  clocks().Publish(1, 0, 16'666'667);
  clocks().Publish(1, 3000, 0);
  ASSERT_TRUE(clocks().Read(1, &r));
  EXPECT_EQ(r.vblank_ns, 1000u) << "a 0 vblank or period was taken";
}

TEST_F(ViewFrameClocksTest, ARemovedViewStaysGoneWhateverStillArrives) {
  clocks().Track(1);
  clocks().Publish(1, 1000, 16'666'667);
  clocks().Forget(1);
  clocks().Publish(1, 2000, 16'666'667);  // a reply still in flight
  ViewFrameClocks::Reading r;
  EXPECT_FALSE(clocks().Read(1, &r));

  clocks().Track(1);  // added back
  EXPECT_FALSE(clocks().Read(1, &r)) << "kept the removed view's vblank";
  clocks().Publish(1, 3000, 16'666'667);
  ASSERT_TRUE(clocks().Read(1, &r));
  EXPECT_EQ(r.vblank_ns, 3000u);
}

TEST_F(ViewFrameClocksTest, AFullTableLeavesTheNextViewOut) {
  for (int64_t id = 1; id <= static_cast<int64_t>(ViewFrameClocks::kSlots);
       ++id) {
    clocks().Track(id);
    clocks().Publish(id, 1000 + id, 16'666'667);
  }
  const auto extra = static_cast<int64_t>(ViewFrameClocks::kSlots) + 1;
  clocks().Track(extra);
  clocks().Publish(extra, 5000, 16'666'667);
  ViewFrameClocks::Reading r;
  EXPECT_FALSE(clocks().Read(extra, &r));
  ASSERT_TRUE(clocks().Read(3, &r));
  EXPECT_EQ(r.vblank_ns, 1003u);

  clocks().Forget(3);  // a slot frees
  clocks().Track(extra);
  clocks().Publish(extra, 5000, 16'666'667);
  ASSERT_TRUE(clocks().Read(extra, &r));
  EXPECT_EQ(r.vblank_ns, 5000u);
}

TEST_F(ViewFrameClocksTest, ClearForgetsEveryView) {
  clocks().Track(1);
  clocks().Track(2);
  clocks().Publish(1, 1000, 16'666'667);
  clocks().Publish(2, 1000, 16'666'667);
  clocks().Clear();
  ViewFrameClocks::Reading r;
  EXPECT_FALSE(clocks().Read(1, &r));
  EXPECT_FALSE(clocks().Read(2, &r));
}

// As for FrameClock: one vblank's set, never half of one, and never another
// view's, while a writer publishes and views come and go in the same slots.
TEST_F(ViewFrameClocksTest, AReaderNeverSeesHalfAnUpdateOrAnotherView) {
  std::atomic<bool> stop{false};
  std::thread writer([&] {
    uint64_t v = 1'000'000;
    while (!stop.load(std::memory_order_relaxed)) {
      // View 1 keeps period == vblank / 1000; view 2, which takes and frees
      // a slot over and over, keeps period == vblank / 10.
      clocks().Track(1);
      clocks().Publish(1, v, static_cast<uint32_t>(v / 1000));
      clocks().Track(2);
      clocks().Publish(2, v, static_cast<uint32_t>(v / 10));
      clocks().Forget(2);
      v += 7;
    }
  });
  int consistent = 0;
  for (int i = 0; i < 200'000; ++i) {
    ViewFrameClocks::Reading r;
    if (clocks().Read(1, &r)) {
      ++consistent;
      ASSERT_EQ(r.period_ns, static_cast<uint32_t>(r.vblank_ns / 1000));
    }
    if (clocks().Read(2, &r)) {
      ASSERT_EQ(r.period_ns, static_cast<uint32_t>(r.vblank_ns / 10));
    }
  }
  stop.store(true);
  writer.join();
  EXPECT_GT(consistent, 0);
}

}  // namespace
