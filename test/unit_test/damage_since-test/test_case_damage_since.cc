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

#include "backend/common/damage_since.h"
#include "gtest/gtest.h"

namespace {

constexpr FlutterSize kSize{100, 50};

void ExpectRect(const FlutterRect& r,
                const double left,
                const double top,
                const double right,
                const double bottom) {
  EXPECT_EQ(r.left, left);
  EXPECT_EQ(r.top, top);
  EXPECT_EQ(r.right, right);
  EXPECT_EQ(r.bottom, bottom);
}

}  // namespace

TEST(DamageSince, ABufferNotSeenBeforeIsDrawnWhole) {
  homescreen::DamageSince d;
  ExpectRect(d.Begin(1, kSize), 0, 0, 100, 50);
}

// Three buffers in turn: each has missed the two frames drawn into the others.
TEST(DamageSince, ABufferIsOwedTheFramesItMissed) {
  homescreen::DamageSince d;
  for (uint64_t b = 1; b <= 3; ++b) {
    d.Begin(b, kSize);
    d.Presented(b, {0, 0, 100, 50});
  }
  d.Begin(1, kSize);
  d.Presented(1, {10, 10, 20, 20});
  d.Begin(2, kSize);
  d.Presented(2, {30, 5, 40, 15});
  ExpectRect(d.Begin(3, kSize), 10, 5, 40, 20);
  d.Presented(3, {0, 0, 1, 1});
  ExpectRect(d.Begin(1, kSize), 0, 0, 40, 15);
}

TEST(DamageSince, TheSameBufferAgainIsOwedNothing) {
  homescreen::DamageSince d;
  d.Begin(1, kSize);
  d.Presented(1, {0, 0, 100, 50});
  const FlutterRect r = d.Begin(1, kSize);
  EXPECT_LE(r.right, r.left);
}

// A frame that changed nothing adds nothing, not the corner at 0,0.
TEST(DamageSince, AnEmptyFrameAddsNothing) {
  homescreen::DamageSince d;
  d.Begin(1, kSize);
  d.Presented(1, {0, 0, 100, 50});
  d.Begin(2, kSize);
  d.Presented(2, {60, 20, 70, 30});
  d.Begin(2, kSize);
  d.Presented(2, {0, 0, 0, 0});
  ExpectRect(d.Begin(1, kSize), 60, 20, 70, 30);
}

// The engine may have drawn half a frame into it.
TEST(DamageSince, ABufferBegunAndNotPresentedIsDrawnWhole) {
  homescreen::DamageSince d;
  d.Begin(1, kSize);
  d.Presented(1, {0, 0, 100, 50});
  d.Begin(1, kSize);
  ExpectRect(d.Begin(1, kSize), 0, 0, 100, 50);
}

TEST(DamageSince, NothingIsKnownAfterClear) {
  homescreen::DamageSince d;
  d.Begin(1, kSize);
  d.Presented(1, {0, 0, 100, 50});
  d.Clear();
  ExpectRect(d.Begin(1, kSize), 0, 0, 100, 50);
}
