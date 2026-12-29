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

// The wait policies behind the refresh pacing. For the dma-buf path, what is
// worth pinning is when the wait may end early (a free slot, a known refresh, a
// prior commit, a recent callback -- all four) and that early never means two
// commits inside one repaint, a wait past the cap, or an occluded surface
// rendering at the refresh rate.

#include <gtest/gtest.h>

#include <chrono>

#include "backend/wayland_vulkan/frame_wait.h"

namespace {

using std::chrono::milliseconds;
using std::chrono::nanoseconds;
using Clock = std::chrono::steady_clock;
using wl_vulkan::FrameWaitDeadline;
using wl_vulkan::kFrameWaitCap;

constexpr uint32_t k60Hz = 16'666'667;
const Clock::time_point kNow = Clock::time_point{} + std::chrono::seconds(10);
// A callback that fired within the last refresh: callbacks are flowing.
const Clock::time_point kRecent = kNow - milliseconds(10);

TEST(FrameWait, NoFreeSlotWaitsForTheCallback) {
  EXPECT_EQ(
      FrameWaitDeadline(kNow, false, kNow - milliseconds(30), kRecent, k60Hz),
      kNow + kFrameWaitCap);
}

TEST(FrameWait, UnknownRefreshWaitsForTheCallback) {
  EXPECT_EQ(FrameWaitDeadline(kNow, true, kNow - milliseconds(30), kRecent, 0),
            kNow + kFrameWaitCap);
}

TEST(FrameWait, FirstFrameWaitsForTheCallback) {
  EXPECT_EQ(FrameWaitDeadline(kNow, true, std::nullopt, kRecent, k60Hz),
            kNow + kFrameWaitCap);
}

TEST(FrameWait, OccludedSurfaceWaitsForTheCap) {
  // Callbacks stopped two refreshes ago; old buffers are still released.
  EXPECT_EQ(FrameWaitDeadline(kNow, true, kNow - milliseconds(4),
                              kNow - milliseconds(34), k60Hz),
            kNow + kFrameWaitCap);
}

TEST(FrameWait, NoCallbackYetWaitsForTheCallback) {
  EXPECT_EQ(FrameWaitDeadline(kNow, true, kNow - milliseconds(4), std::nullopt,
                              k60Hz),
            kNow + kFrameWaitCap);
}

TEST(FrameWait, LateCallbackStillCounts) {
  // The last callback landed a refresh and a half ago: late, but flowing.
  const Clock::time_point commit = kNow - milliseconds(4);
  EXPECT_EQ(
      FrameWaitDeadline(kNow, true, commit, kNow - milliseconds(25), k60Hz),
      commit + nanoseconds(12'500'000));
}

TEST(FrameWait, FreeSlotEndsThreeQuartersOfARefreshAfterTheCommit) {
  const Clock::time_point commit = kNow - milliseconds(4);
  EXPECT_EQ(FrameWaitDeadline(kNow, true, commit, kRecent, k60Hz),
            commit + nanoseconds(12'500'000));
}

TEST(FrameWait, NeverAllowsTwoCommitsInOneRepaint) {
  // However the frame start drifts, the next commit is more than half a
  // refresh after the last one.
  for (int ms = 0; ms <= 40; ++ms) {
    const Clock::time_point commit = kNow - milliseconds(ms);
    const auto deadline = FrameWaitDeadline(kNow, true, commit, kRecent, k60Hz);
    EXPECT_GT(deadline - commit, nanoseconds(k60Hz / 2)) << ms << " ms";
  }
}

TEST(FrameWait, AnOldCommitDoesNotWait) {
  EXPECT_EQ(
      FrameWaitDeadline(kNow, true, kNow - milliseconds(30), kRecent, k60Hz),
      kNow);
}

TEST(FrameWait, NeverPastTheCap) {
  // A refresh period long enough to push the spacing past the cap.
  EXPECT_EQ(FrameWaitDeadline(kNow, true, kNow, kRecent, 1'000'000'000),
            kNow + kFrameWaitCap);
}

// Early starts are for a WSI that hands its frames to the compositor to queue.
// Any other may wait for a callback that a hidden window never gets.
constexpr uint32_t Mesa(const uint32_t major, const uint32_t minor) {
  return major << 22 | minor << 12;
}

TEST(WsiQueuesFrames, RecentMesaWithFifo) {
  EXPECT_TRUE(wl_vulkan::WsiQueuesFrames(true, Mesa(25, 0), true));
  EXPECT_TRUE(wl_vulkan::WsiQueuesFrames(true, Mesa(26, 3), true));
}

TEST(WsiQueuesFrames, NothingElse) {
  EXPECT_FALSE(wl_vulkan::WsiQueuesFrames(true, Mesa(26, 3), false));
  EXPECT_FALSE(wl_vulkan::WsiQueuesFrames(true, Mesa(24, 3), true));
  EXPECT_FALSE(wl_vulkan::WsiQueuesFrames(false, Mesa(512, 0), true));
}

// When a swapchain frame may start. Only a few commits may be unanswered, and
// only while callbacks arrive and an image is free: that is what keeps a
// surface nobody shows from acquiring an image the compositor never releases.
using wl_vulkan::MayStartFrame;

TEST(MayStartFrame, EverythingAnsweredStarts) {
  EXPECT_TRUE(MayStartFrame(0, 0, 2, kNow, std::nullopt, 0));
}

TEST(MayStartFrame, UnansweredStartsWhileCallbacksArrive) {
  EXPECT_TRUE(MayStartFrame(1, 1, 3, kNow, kRecent, k60Hz));
  EXPECT_TRUE(MayStartFrame(2, 2, 4, kNow, kRecent, k60Hz));
}

TEST(MayStartFrame, MoreThanAskedForWaits) {
  EXPECT_FALSE(MayStartFrame(1, 0, 8, kNow, kRecent, k60Hz));
  EXPECT_FALSE(MayStartFrame(2, 1, 8, kNow, kRecent, k60Hz));
}

TEST(MayStartFrame, NoFreeImageWaits) {
  EXPECT_FALSE(MayStartFrame(1, 1, 2, kNow, kRecent, k60Hz));
  EXPECT_FALSE(MayStartFrame(2, 2, 3, kNow, kRecent, k60Hz));
}

TEST(MayStartFrame, NeverShownWaits) {
  EXPECT_FALSE(MayStartFrame(1, 1, 4, kNow, std::nullopt, k60Hz));
}

TEST(MayStartFrame, CallbacksStoppedWaits) {
  EXPECT_FALSE(MayStartFrame(1, 1, 4, kNow, kNow - milliseconds(34), k60Hz));
}

TEST(MayStartFrame, UnknownRefreshWaits) {
  EXPECT_FALSE(MayStartFrame(1, 1, 4, kNow, kRecent, 0));
}

}  // namespace
