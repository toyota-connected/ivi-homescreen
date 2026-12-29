/*
 * Copyright 2020-2026 Toyota Connected North America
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

// Pacing vsync to the display: at most one baton per refresh, a second request
// in the same refresh deferred to the next vblank, an idle display still woken
// at once.
//
// As in the park tests, no engine is wired, so HasParkedBaton() reads whether
// the baton was handed out. The clock and the deferred delivery go through the
// provider's test seam: the test sets the time, sees what was scheduled and
// fires it.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <ctime>
#include <thread>
#include <vector>

#include "task_runner.h"
#include "vsync/ivsync_provider.h"

namespace {

constexpr intptr_t kBaton = 0x1234;
constexpr uint64_t kPeriod = 16'666'667;
constexpr uint64_t kVblank = 1'000'000'000;  // a presentation at 1 s
constexpr uint64_t kMs = 1'000'000;

class WiredRunner {
 public:
  WiredRunner() : runner_("vsync-pace-test", engine_) {}
  TaskRunner* get() { return &runner_; }

 private:
  FLUTTER_API_SYMBOL(FlutterEngine) engine_ { nullptr };
  TaskRunner runner_;
};

class VsyncPace : public ::testing::Test {
 protected:
  void SetUp() override {
    vsync_.SetEngine(nullptr, runner_.get());
    vsync_.SetPeriodNs(static_cast<uint32_t>(kPeriod));
    vsync_.SetPaceToVblank(true);
    vsync_.SetPacingClockForTest(
        [this] { return now_; },
        [this](uint64_t due) { scheduled_.push_back(due); });
  }

  // A presentation at `at`: the flip hands back whatever baton is held.
  void Present(uint64_t at) {
    now_ = at;
    vsync_.DeliverVsync(at);
  }

  // The engine asks for a frame at `at`; true when it was answered at once.
  bool Request(uint64_t at) {
    now_ = at;
    vsync_.SubmitBaton(nullptr, kBaton);
    return !vsync_.HasParkedBaton();
  }

  WiredRunner runner_;
  ivi::IVsyncProvider vsync_;
  uint64_t now_{0};
  std::vector<uint64_t> scheduled_;
};

// A source that takes a frame while the one before waits to be shown.
class VsyncPaceLate : public ::testing::Test {
 protected:
  class Provider : public ivi::IVsyncProvider {
   protected:
    [[nodiscard]] bool StartsOverLatePresent() const override { return true; }
  };

  // A frame started on kVblank and still in flight at the vblank after it,
  // where the request held for that one is due.
  void SetUp() override {
    vsync_.SetEngine(nullptr, runner_.get());
    vsync_.SetPeriodNs(static_cast<uint32_t>(kPeriod));
    vsync_.SetPaceToVblank(true);
    vsync_.SetPacingClockForTest(
        [this] { return now_; },
        [this](uint64_t due) { scheduled_.push_back(due); });
    now_ = kVblank;
    vsync_.DeliverVsync(kVblank);
    ASSERT_TRUE(Request(kVblank + 1 * kMs));
    vsync_.SetSourcePending(true);
    ASSERT_FALSE(Request(kVblank + 2 * kMs));
    vsync_.SetSourcePending(false);
    ASSERT_FALSE(Request(kVblank + 3 * kMs));
    vsync_.SetSourcePending(true);
    now_ = kVblank + kPeriod;
    vsync_.FireDeferredForTest();
  }
  bool Request(uint64_t at) {
    now_ = at;
    vsync_.SubmitBaton(nullptr, kBaton);
    return !vsync_.HasParkedBaton();
  }
  void Shown(uint64_t vblank, uint64_t at) {
    now_ = at;
    vsync_.SetSourcePending(false);
    vsync_.DeliverVsync(vblank);
  }

  WiredRunner runner_;
  Provider vsync_;
  uint64_t now_{0};
  std::vector<uint64_t> scheduled_;
};

}  // namespace

TEST_F(VsyncPaceLate, AFrameThatMissedItsVblankDoesNotHoldTheNext) {
  EXPECT_FALSE(vsync_.HasParkedBaton()) << "answered on the vblank";
}

// The late frame is shown a vblank later, which starts a frame as usual.
TEST_F(VsyncPaceLate, ItsFlipAVblankLaterAnswersAsUsual) {
  ASSERT_FALSE(Request(kVblank + kPeriod + 1 * kMs));
  Shown(kVblank + 2 * kPeriod, kVblank + 2 * kPeriod - 1 * kMs);
  EXPECT_FALSE(vsync_.HasParkedBaton());
}

// It was not late: its flip was only reported after the vblank.
TEST_F(VsyncPaceLate, AFlipReportedAfterItsVblankStartsNoSecondFrame) {
  ASSERT_FALSE(Request(kVblank + kPeriod + kMs / 10));
  Shown(kVblank + kPeriod, kVblank + kPeriod + kMs / 5);
  EXPECT_TRUE(vsync_.HasParkedBaton()) << "a second frame in one refresh";
  EXPECT_EQ(scheduled_.back(), kVblank + 2 * kPeriod);
  now_ = kVblank + 2 * kPeriod;
  vsync_.FireDeferredForTest();
  EXPECT_FALSE(vsync_.HasParkedBaton());
}

TEST_F(VsyncPaceLate, ThatFlipIsForgottenAfterOne) {
  Shown(kVblank + kPeriod, kVblank + kPeriod + kMs / 5);
  ASSERT_FALSE(Request(kVblank + kPeriod + 1 * kMs));
  Shown(kVblank + 2 * kPeriod, kVblank + 2 * kPeriod);
  EXPECT_FALSE(vsync_.HasParkedBaton());
}

TEST_F(VsyncPace, OffAnswersEveryRequestAtOnce) {
  vsync_.SetPaceToVblank(false);
  Present(kVblank);
  EXPECT_TRUE(Request(kVblank + 1 * kMs));
  EXPECT_TRUE(Request(kVblank + 2 * kMs));
  EXPECT_TRUE(Request(kVblank + 3 * kMs));
  EXPECT_TRUE(scheduled_.empty());
}

TEST_F(VsyncPace, ASecondRequestInARefreshWaitsForTheNextVblank) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs)) << "the first is answered at once";

  EXPECT_FALSE(Request(kVblank + 2 * kMs))
      << "a baton already went out this refresh";
  ASSERT_EQ(scheduled_.size(), 1U);
  EXPECT_EQ(scheduled_[0], kVblank + kPeriod) << "due at the next vblank";

  now_ = kVblank + kPeriod;
  vsync_.FireDeferredForTest();
  EXPECT_FALSE(vsync_.HasParkedBaton()) << "handed out on the vblank";
}

TEST_F(VsyncPace, ADeferredFrameStartsOnItsVblank) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  now_ = kVblank + kPeriod + 300'000;  // the timer fires a little late
  vsync_.FireDeferredForTest();
  ASSERT_FALSE(vsync_.HasParkedBaton());

  // Counted from the vblank, not from when the timer ran: the next request in
  // this refresh waits for the one after it.
  EXPECT_FALSE(Request(kVblank + kPeriod + 1 * kMs));
  ASSERT_EQ(scheduled_.size(), 2U);
  EXPECT_EQ(scheduled_[1], kVblank + 2 * kPeriod);
}

TEST_F(VsyncPace, AnIdleDisplayIsWokenAtOnce) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  // Nothing for a few refreshes, then input.
  EXPECT_TRUE(Request(kVblank + 3 * kPeriod + 5 * kMs));
  EXPECT_TRUE(scheduled_.empty());
}

TEST_F(VsyncPace, TheFirstRequestIsAnsweredAtOnce) {
  EXPECT_TRUE(Request(5 * kMs)) << "no presentation yet";
  EXPECT_TRUE(scheduled_.empty());
}

TEST_F(VsyncPace, AFlipBeforeTheTimerDeliversAndDisarmsIt) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  vsync_.SetSourcePending(true);  // that frame is presented
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  EXPECT_TRUE(scheduled_.empty()) << "a present is in flight: its flip answers";

  vsync_.SetSourcePending(false);
  Present(kVblank + kPeriod);
  EXPECT_FALSE(vsync_.HasParkedBaton()) << "the flip hands it back";

  // A request after that flip in the same refresh is deferred again, and the
  // flip disarmed the earlier delivery so nothing fires twice.
  vsync_.FireDeferredForTest();
  EXPECT_FALSE(Request(kVblank + kPeriod + 2 * kMs));
  ASSERT_EQ(scheduled_.size(), 1U);
  EXPECT_EQ(scheduled_[0], kVblank + 2 * kPeriod);
}

TEST_F(VsyncPace, AFlipWhileDeferredHandsTheBatonBackOnTheFlip) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  ASSERT_EQ(scheduled_.size(), 1U);

  Present(kVblank + kPeriod);
  EXPECT_FALSE(vsync_.HasParkedBaton());

  vsync_.SubmitBaton(nullptr, kBaton);  // the next request, deferred
  ASSERT_TRUE(vsync_.HasParkedBaton());
  // The timer armed for the first deferral must not answer this one: it is
  // due at a vblank the flip already served.
  EXPECT_EQ(scheduled_.back(), kVblank + 2 * kPeriod);
}

TEST_F(VsyncPace, APresentInFlightAtTheVblankLeavesItToTheFlip) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));

  vsync_.SetSourcePending(true);  // a present went out before the timer ran
  now_ = kVblank + kPeriod;
  vsync_.FireDeferredForTest();
  EXPECT_TRUE(vsync_.HasParkedBaton()) << "its flip returns the baton";

  vsync_.SetSourcePending(false);
  Present(kVblank + kPeriod + 1 * kMs);
  EXPECT_FALSE(vsync_.HasParkedBaton());
}

TEST_F(VsyncPace, ParkingHoldsADeferredBaton) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));

  vsync_.SetParked(true);
  now_ = kVblank + kPeriod;
  vsync_.FireDeferredForTest();
  EXPECT_TRUE(vsync_.HasParkedBaton()) << "parked: the timer must not deliver";

  vsync_.SetParked(false);
  EXPECT_FALSE(vsync_.HasParkedBaton());
}

TEST_F(VsyncPace, RepeatedRequestsArmOneDelivery) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  ASSERT_FALSE(Request(kVblank + 3 * kMs));
  EXPECT_EQ(scheduled_.size(), 1U);
}

TEST_F(VsyncPace, StoppingDropsADeferredDelivery) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  vsync_.Stop();
  vsync_.FireDeferredForTest();  // must not touch a stopped provider's engine
  SUCCEED();
}

TEST_F(VsyncPace, AFlipHandsBackAtOnceByDefault) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  // A presentation in the same refresh still delivers.
  Present(kVblank + 3 * kMs);
  EXPECT_FALSE(vsync_.HasParkedBaton());
}

TEST_F(VsyncPace, WithPaceFlipsAnOlderFramesPresentationWaits) {
  vsync_.SetPaceFlips(true);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs)) << "the first frame of the refresh";
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  ASSERT_EQ(scheduled_.size(), 1U);

  // An older frame is shown on this refresh's vblank, after the baton went
  // out: it must not start a second frame.
  Present(kVblank);
  EXPECT_TRUE(vsync_.HasParkedBaton()) << "left for the next vblank";
  ASSERT_FALSE(scheduled_.empty());
  EXPECT_EQ(scheduled_.back(), kVblank + kPeriod);

  now_ = kVblank + kPeriod;
  vsync_.FireDeferredForTest();
  EXPECT_FALSE(vsync_.HasParkedBaton()) << "handed out on the vblank";
}

TEST_F(VsyncPace, WithPaceFlipsANextRefreshPresentationDelivers) {
  vsync_.SetPaceFlips(true);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  Present(kVblank + kPeriod);
  EXPECT_FALSE(vsync_.HasParkedBaton()) << "a new refresh: delivered at once";
}

TEST_F(VsyncPace, WithPaceFlipsAPresentationWithNoBatonArmsNothing) {
  vsync_.SetPaceFlips(true);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  Present(kVblank);  // nothing parked
  EXPECT_TRUE(scheduled_.empty());
}

TEST_F(VsyncPace, KeepPhaseDefersARequestInTheRefreshAfterAHandOut) {
  vsync_.SetPaceKeepPhase(true);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  EXPECT_FALSE(Request(kVblank + kPeriod + 6 * kMs));
  ASSERT_EQ(scheduled_.size(), 1U);
  EXPECT_EQ(scheduled_[0], kVblank + 2 * kPeriod);
}

TEST_F(VsyncPace, KeepPhaseAnswersARequestWithinTheStartWindowAtOnce) {
  vsync_.SetPaceKeepPhase(true);
  vsync_.SetPaceStartWindow(2 * kMs);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  // The next refresh has no baton out yet, and has only just begun.
  EXPECT_TRUE(Request(kVblank + kPeriod + 1 * kMs));
  EXPECT_TRUE(scheduled_.empty());
}

TEST_F(VsyncPace, KeepPhaseDefersARequestPastTheStartWindow) {
  vsync_.SetPaceKeepPhase(true);
  vsync_.SetPaceStartWindow(2 * kMs);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  EXPECT_FALSE(Request(kVblank + kPeriod + 3 * kMs));
  ASSERT_EQ(scheduled_.size(), 1U);
  EXPECT_EQ(scheduled_[0], kVblank + 2 * kPeriod);
}

TEST_F(VsyncPace, TheStartWindowIncludesItsLastNanosecond) {
  vsync_.SetPaceKeepPhase(true);
  vsync_.SetPaceStartWindow(2 * kMs);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  EXPECT_TRUE(Request(kVblank + kPeriod + 2 * kMs));
  EXPECT_TRUE(scheduled_.empty());
}

TEST_F(VsyncPace, ARequestJustPastTheStartWindowWaits) {
  vsync_.SetPaceKeepPhase(true);
  vsync_.SetPaceStartWindow(2 * kMs);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  EXPECT_FALSE(Request(kVblank + kPeriod + 2 * kMs + 1));
  ASSERT_EQ(scheduled_.size(), 1U);
  EXPECT_EQ(scheduled_[0], kVblank + 2 * kPeriod);
}

TEST_F(VsyncPace, AtMostHalfAPeriodOfTheStartWindowCounts) {
  vsync_.SetPaceKeepPhase(true);
  vsync_.SetPaceStartWindow(kPeriod);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  EXPECT_FALSE(Request(kVblank + kPeriod + kPeriod / 2 + 1 * kMs))
      << "keep-phase still holds the second half of the refresh";
  ASSERT_EQ(scheduled_.size(), 1U);
  EXPECT_EQ(scheduled_[0], kVblank + 2 * kPeriod);
}

TEST_F(VsyncPace, AStartInTheWindowLeavesAnArmedWaitNothingToDeliver) {
  vsync_.SetPaceKeepPhase(true);
  vsync_.SetPaceStartWindow(2 * kMs);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  // Mid-refresh: parked and armed for the next vblank.
  ASSERT_FALSE(Request(kVblank + 5 * kMs));
  ASSERT_EQ(scheduled_.size(), 1U);
  // The wait has not fired yet when the request comes again in the window.
  EXPECT_TRUE(Request(kVblank + kPeriod + 1 * kMs));
  vsync_.FireDeferredForTest();  // nothing left to hand out
  EXPECT_FALSE(Request(kVblank + kPeriod + 1 * kMs + 500'000))
      << "one frame in the refresh";
  EXPECT_EQ(scheduled_.back(), kVblank + 2 * kPeriod);
}

TEST_F(VsyncPace, TheStartWindowStartsNoSecondFrameInARefresh) {
  vsync_.SetPaceKeepPhase(true);
  vsync_.SetPaceStartWindow(2 * kMs);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 0 * kMs));
  // A baton already went out this refresh: still the next vblank.
  EXPECT_FALSE(Request(kVblank + 1 * kMs));
  ASSERT_EQ(scheduled_.size(), 1U);
  EXPECT_EQ(scheduled_[0], kVblank + kPeriod);
}

TEST_F(VsyncPace, AVblankJustBeforeARealOneStartsNoSecondFrameInItsRefresh) {
  vsync_.SetPaceFlips(true);
  vsync_.SetPaceKeepPhase(true);
  vsync_.SetPaceStartWindow(2 * kMs);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 5 * kMs));
  now_ = kVblank + kPeriod + 100'000;
  vsync_.FireDeferredForTest();
  ASSERT_FALSE(vsync_.HasParkedBaton());
  // The display's refresh runs a little long: its vblank lands 30 us after
  // the one counted from the last presentation.
  constexpr uint64_t kLate = 30'000;
  Present(kVblank + kPeriod + kLate);
  ASSERT_FALSE(Request(kVblank + kPeriod + 1 * kMs));
  now_ = kVblank + 2 * kPeriod + 100'000;
  vsync_.FireDeferredForTest();
  ASSERT_FALSE(vsync_.HasParkedBaton()) << "handed out on the counted vblank";

  // That frame is the refresh's, though its vblank fell just before the real
  // one: a request in the start window waits for the next, counted from the
  // latest presentation.
  EXPECT_FALSE(Request(kVblank + 2 * kPeriod + 1 * kMs));
  ASSERT_FALSE(scheduled_.empty());
  EXPECT_EQ(scheduled_.back(), kVblank + 3 * kPeriod + kLate);
}

TEST_F(VsyncPace, ALatePresentationStartsNoSecondFrameInARefresh) {
  vsync_.SetPaceFlips(true);
  vsync_.SetPaceKeepPhase(true);
  vsync_.SetPaceStartWindow(2 * kMs);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 5 * kMs));
  now_ = kVblank + kPeriod + 100'000;
  vsync_.FireDeferredForTest();
  ASSERT_FALSE(vsync_.HasParkedBaton());
  ASSERT_FALSE(Request(kVblank + kPeriod + 5 * kMs));
  // The presentation of the last refresh's vblank comes after the next one,
  // before the timer: it hands the baton out in this refresh.
  now_ = kVblank + 2 * kPeriod + 200'000;
  vsync_.DeliverVsync(kVblank + kPeriod);
  ASSERT_FALSE(vsync_.HasParkedBaton());

  EXPECT_FALSE(Request(kVblank + 2 * kPeriod + 1 * kMs))
      << "a baton already went out this refresh";
  ASSERT_FALSE(scheduled_.empty());
  EXPECT_EQ(scheduled_.back(), kVblank + 3 * kPeriod);
}

TEST_F(VsyncPace, WithoutKeepPhaseThatRequestIsAnsweredAtOnce) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  EXPECT_TRUE(Request(kVblank + kPeriod + 6 * kMs));
}

// The real timer, end to end: a deferred baton is handed out by the runner's
// io_context once the vblank passes.
TEST(VsyncPaceTimer, TheRunnerDeliversADeferredBaton) {
  WiredRunner runner;
  ivi::IVsyncProvider vsync;
  vsync.SetEngine(nullptr, runner.get());
  vsync.SetPeriodNs(static_cast<uint32_t>(kPeriod));
  vsync.SetPaceToVblank(true);

  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const uint64_t now = static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
                       static_cast<uint64_t>(ts.tv_nsec);
  vsync.DeliverVsync(now);
  vsync.SubmitBaton(nullptr, kBaton);
  ASSERT_FALSE(vsync.HasParkedBaton());
  vsync.SubmitBaton(nullptr, kBaton);
  ASSERT_TRUE(vsync.HasParkedBaton()) << "deferred to the next vblank";

  for (int i = 0; i < 200 && vsync.HasParkedBaton(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_FALSE(vsync.HasParkedBaton()) << "the timer handed it out";
  vsync.Stop();
}

TEST_F(VsyncPace, WithPaceFlipsADiscardInTheSameRefreshWaits) {
  vsync_.SetPaceFlips(true);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  now_ = kVblank + 3 * kMs;
  vsync_.DeliverDiscard();  // an older commit replaced before it was shown
  EXPECT_TRUE(vsync_.HasParkedBaton()) << "not a second frame this refresh";
  EXPECT_EQ(scheduled_.back(), kVblank + kPeriod);
}

TEST_F(VsyncPace, AStaleDeferredDueDoesNotDeliver) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  Present(kVblank + kPeriod);  // the flip delivers and disarms
  ASSERT_FALSE(vsync_.HasParkedBaton());
  vsync_.FireDeferredForTest();  // the old wait fires late
  EXPECT_FALSE(vsync_.HasParkedBaton());
}

namespace {
uint64_t MonotonicNowNs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
         static_cast<uint64_t>(ts.tv_nsec);
}

// Defers one baton to the next vblank and waits for the runner to hand it out.
bool DeferredBatonIsDelivered(ivi::IVsyncProvider& vsync) {
  vsync.DeliverVsync(MonotonicNowNs());
  vsync.SubmitBaton(nullptr, kBaton);
  if (vsync.HasParkedBaton()) {
    return false;  // the first request must be answered at once
  }
  vsync.SubmitBaton(nullptr, kBaton);
  if (!vsync.HasParkedBaton()) {
    return false;  // the second must wait for the vblank
  }
  for (int i = 0; i < 200 && vsync.HasParkedBaton(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return !vsync.HasParkedBaton();
}
}  // namespace

// A Wayland display's provider outlives the view whose runner it was wired to,
// and is wired to the next view's runner.
TEST(VsyncPaceTimer, AStoppedProviderDeliversOnTheNextRunner) {
  ivi::IVsyncProvider vsync;
  vsync.SetPeriodNs(static_cast<uint32_t>(kPeriod));
  vsync.SetPaceToVblank(true);
  {
    WiredRunner first;
    vsync.SetEngine(nullptr, first.get());
    EXPECT_TRUE(DeferredBatonIsDelivered(vsync));
    vsync.Stop();
  }
  WiredRunner second;
  vsync.SetEngine(nullptr, second.get());
  EXPECT_TRUE(DeferredBatonIsDelivered(vsync)) << "the waits reach it again";
  vsync.Stop();
}

TEST(VsyncPaceTimer, AWaitStillArmedWhenTheRunnerGoesIsHarmless) {
  ivi::IVsyncProvider vsync;
  vsync.SetPeriodNs(static_cast<uint32_t>(kPeriod));
  vsync.SetPaceToVblank(true);
  {
    WiredRunner runner;
    vsync.SetEngine(nullptr, runner.get());
    vsync.DeliverVsync(MonotonicNowNs());
    vsync.SubmitBaton(nullptr, kBaton);
    vsync.SubmitBaton(nullptr, kBaton);  // armed for the next vblank
    vsync.Stop();
  }  // the runner and its io_context go first, as on Wayland
  SUCCEED();
}

TEST_F(VsyncPace, AHandOutPhaseMovesTheDeferredDelivery) {
  vsync_.SetPaceHandOutPhase(-3 * kMs);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  ASSERT_EQ(scheduled_.size(), 1U);
  EXPECT_EQ(scheduled_[0], kVblank + kPeriod - 3 * kMs);
  now_ = scheduled_[0];
  vsync_.FireDeferredForTest();
  EXPECT_FALSE(vsync_.HasParkedBaton());
}

TEST_F(VsyncPace, TheHandOutPhaseIsClampedToHalfAPeriod) {
  vsync_.SetPaceHandOutPhase(-20 * kMs);
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  EXPECT_EQ(scheduled_.back(), kVblank + kPeriod - kPeriod / 2);
  vsync_.SetPaceHandOutPhase(20 * kMs);
  now_ = kVblank + kPeriod + 1 * kMs;
  vsync_.FireDeferredForTest();
  ASSERT_FALSE(Request(kVblank + kPeriod + 2 * kMs));
  EXPECT_EQ(scheduled_.back(), kVblank + 2 * kPeriod + kPeriod / 2);
}

TEST_F(VsyncPace, AHeldRequestCanBeAnsweredEarly) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));

  now_ = kVblank + 6 * kMs;
  EXPECT_TRUE(vsync_.AnswerHeldRequest());
  EXPECT_FALSE(vsync_.HasParkedBaton());

  // One per call: the next request waits for the vblank as before, and the
  // timer armed for the one answered does not answer it.
  EXPECT_FALSE(Request(kVblank + 7 * kMs));
  EXPECT_EQ(scheduled_.back(), kVblank + kPeriod);
  EXPECT_TRUE(vsync_.HasParkedBaton());
}

TEST_F(VsyncPace, WithNothingHeldThereIsNothingToAnswer) {
  Present(kVblank);
  EXPECT_FALSE(vsync_.AnswerHeldRequest());
  // And the refresh's one request is still answered at once.
  EXPECT_TRUE(Request(kVblank + 1 * kMs));
}

TEST_F(VsyncPace, AParkedViewIsNotAnsweredEarly) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  vsync_.SetParked(true);
  EXPECT_FALSE(vsync_.AnswerHeldRequest());
  EXPECT_TRUE(vsync_.HasParkedBaton());
}

TEST_F(VsyncPace, ASkippedVblankStartsNoFrame) {
  Present(kVblank);
  ASSERT_TRUE(Request(kVblank + 1 * kMs));
  ASSERT_FALSE(Request(kVblank + 2 * kMs));
  now_ = kVblank + 5 * kMs;
  vsync_.SkipNextVblank();
  EXPECT_EQ(scheduled_.back(), kVblank + 2 * kPeriod);

  // Nor does the flip that lands on it.
  Present(kVblank + kPeriod);
  EXPECT_TRUE(vsync_.HasParkedBaton());

  now_ = kVblank + 2 * kPeriod;
  vsync_.FireDeferredForTest();
  EXPECT_FALSE(vsync_.HasParkedBaton());

  // One vblank only.
  EXPECT_FALSE(Request(kVblank + 2 * kPeriod + 1 * kMs));
  Present(kVblank + 3 * kPeriod);
  EXPECT_FALSE(vsync_.HasParkedBaton());
}

TEST_F(VsyncPace, ARequestMadeInASkipIsAnsweredAfterIt) {
  Present(kVblank);
  now_ = kVblank + 1 * kMs;
  vsync_.SkipNextVblank();
  EXPECT_FALSE(Request(kVblank + 2 * kMs));
  ASSERT_FALSE(scheduled_.empty()) << "something has to answer it";
  EXPECT_EQ(scheduled_.back(), kVblank + 2 * kPeriod);
}

TEST_F(VsyncPace, ASkipIsOverByItself) {
  Present(kVblank);
  now_ = kVblank + 1 * kMs;
  vsync_.SkipNextVblank();
  EXPECT_TRUE(Request(kVblank + 5 * kPeriod)) << "an idle display wakes";
}
