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

#include <cstdint>
#include <memory>
#include <vector>

#include <gtest/gtest.h>

#include "wayland/key_merge.h"
#include "wayland/seat_devices.h"

namespace {

struct Seat {
  int32_t ordinal;
};

std::vector<std::unique_ptr<Seat>> Seats(std::initializer_list<int32_t> o) {
  std::vector<std::unique_ptr<Seat>> seats;
  for (const int32_t ordinal : o) {
    seats.push_back(std::make_unique<Seat>(Seat{ordinal}));
  }
  return seats;
}

constexpr uint32_t kA = 30;      // KEY_A
constexpr uint32_t kShift = 42;  // KEY_LEFTSHIFT

}  // namespace

TEST(SeatDevices, TheFirstSeatKeepsTheLoneSeatsIds) {
  EXPECT_EQ(SeatPointerDevice(0), 0);
  EXPECT_EQ(SeatTouchDevice(0, 0), 0);
  EXPECT_EQ(SeatTouchDevice(0, 7), 7);
}

TEST(SeatDevices, SeatsDoNotShareIds) {
  EXPECT_NE(SeatPointerDevice(1), SeatPointerDevice(0));
  EXPECT_NE(SeatTouchDevice(1, 3), SeatTouchDevice(0, 3));
  EXPECT_NE(SeatTouchDevice(2, 3), SeatTouchDevice(1, 3));
  EXPECT_EQ(SeatOrdinalOfDevice(SeatPointerDevice(0)), 0);
  EXPECT_EQ(SeatOrdinalOfDevice(SeatPointerDevice(3)), 3);
}

TEST(SeatDevices, ASeatTakesTheLowestFreeOrdinal) {
  EXPECT_EQ(FreeSeatOrdinal(Seats({})), 0);
  EXPECT_EQ(FreeSeatOrdinal(Seats({0, 1})), 2);
  EXPECT_EQ(FreeSeatOrdinal(Seats({1, 2})), 0);
  EXPECT_EQ(FreeSeatOrdinal(Seats({2, 0})), 1);
}

TEST(KeyMerge, ALoneKeyboardPassesEverything) {
  KeyMerge m;
  int kb;
  EXPECT_TRUE(m.Key(&kb, kA, true, false));
  EXPECT_TRUE(m.Key(&kb, kA, true, true));
  EXPECT_TRUE(m.Key(&kb, kA, false, false));
  // A release whose press came before focus.
  EXPECT_TRUE(m.Key(&kb, kShift, false, false));
}

TEST(KeyMerge, AKeyHeldOnTwoKeyboardsGoesDownAndUpOnce) {
  KeyMerge m;
  int one;
  int two;
  EXPECT_TRUE(m.Key(&one, kShift, true, false));
  EXPECT_FALSE(m.Key(&two, kShift, true, false));
  EXPECT_FALSE(m.Key(&one, kShift, false, false));
  EXPECT_TRUE(m.Held(kShift));
  EXPECT_TRUE(m.Key(&two, kShift, false, false));
  EXPECT_FALSE(m.Held(kShift));
}

TEST(KeyMerge, OnlyTheFirstKeyboardToPressAKeyRepeatsIt) {
  KeyMerge m;
  int one;
  int two;
  EXPECT_TRUE(m.Key(&one, kA, true, false));
  EXPECT_FALSE(m.Key(&two, kA, true, false));
  EXPECT_TRUE(m.Key(&one, kA, true, true));
  EXPECT_FALSE(m.Key(&two, kA, true, true));
  // A repeat from a keyboard that never pressed it.
  int three;
  EXPECT_FALSE(m.Key(&three, kA, true, true));
}

TEST(KeyMerge, TheRepeatPassesToAKeyboardStillHoldingTheKey) {
  KeyMerge m;
  int one;
  int two;
  EXPECT_TRUE(m.Key(&one, kA, true, false));
  EXPECT_FALSE(m.Key(&two, kA, true, false));
  EXPECT_FALSE(m.Key(&one, kA, false, false));
  EXPECT_TRUE(m.Key(&two, kA, true, true));
  // And when the first keyboard goes away instead of letting go.
  int three;
  EXPECT_TRUE(m.Key(&three, kShift, true, false));
  EXPECT_FALSE(m.Key(&two, kShift, true, false));
  m.Drop(&three);
  EXPECT_TRUE(m.Key(&two, kShift, true, true));
}

TEST(KeyMerge, AStrayReleaseIsHeldBackWhileAnotherKeyboardHoldsTheKey) {
  KeyMerge m;
  int one;
  int two;
  EXPECT_TRUE(m.Key(&one, kA, true, false));
  EXPECT_FALSE(m.Key(&two, kA, false, false));
  EXPECT_TRUE(m.Key(&one, kA, false, false));
}

TEST(KeyMerge, ADroppedKeyboardsKeysAreForgotten) {
  KeyMerge m;
  int one;
  int two;
  EXPECT_TRUE(m.Key(&one, kA, true, false));
  m.Drop(&one);
  EXPECT_FALSE(m.Held(kA));
  // Another keyboard pressing it now is a new press.
  EXPECT_TRUE(m.Key(&two, kA, true, false));
}
