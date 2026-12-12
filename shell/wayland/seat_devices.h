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

#pragma once

#include <cstdint>

// The Flutter device ids of a seat's pointer and touch contacts.  Each seat
// has its own pointer and its own touch, and the engine keeps the state of
// each device by id, so two seats must not share one.  A seat is given the
// lowest ordinal no other seat holds; seat 0 keeps the ids a lone seat has
// always had (the mouse is 0, a contact is its wl_touch id), and seat n puts
// n in the high half.  wl_touch ids are small in every compositor seen; one
// past 16 bits would meet the next seat's.

constexpr int32_t kSeatDeviceShift = 16;

constexpr int32_t SeatPointerDevice(const int32_t ordinal) {
  return ordinal << kSeatDeviceShift;
}

constexpr int32_t SeatTouchDevice(const int32_t ordinal, const int32_t id) {
  return ordinal == 0 ? id : SeatPointerDevice(ordinal) | (id & 0xFFFF);
}

// The ordinal of the seat a pointer device id came from.
constexpr int32_t SeatOrdinalOfDevice(const int32_t device) {
  return device >> kSeatDeviceShift;
}

// The lowest ordinal none of @p seats holds.  @p seats is a range of records
// with an `ordinal`.
template <typename Seats>
int32_t FreeSeatOrdinal(const Seats& seats) {
  int32_t ordinal = 0;
  for (bool taken = true; taken;) {
    taken = false;
    for (const auto& s : seats) {
      if (s->ordinal == ordinal) {
        taken = true;
        ++ordinal;
        break;
      }
    }
  }
  return ordinal;
}
