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

#include "vsync/frame_clock.h"

namespace ivi {

FrameClock& FrameClock::Instance() {
  // Leaked on purpose: a producer thread may read it while static
  // destructors run.
  static auto* clock = new FrameClock();
  return *clock;
}

void FrameClock::WriteLocked(const Reading& reading) {
  const uint32_t seq = seq_.load(std::memory_order_relaxed);
  seq_.store(seq + 1, std::memory_order_relaxed);  // odd: write in progress
  std::atomic_thread_fence(std::memory_order_release);
  vblank_ns_.store(reading.vblank_ns, std::memory_order_relaxed);
  period_ns_.store(reading.period_ns, std::memory_order_relaxed);
  hand_out_ns_.store(reading.hand_out_ns, std::memory_order_relaxed);
  paced_.store(reading.paced, std::memory_order_relaxed);
  seq_.store(seq + 2, std::memory_order_release);
}

void FrameClock::SetState(const State state) {
  const std::lock_guard<std::mutex> lock(writer_mu_);
  WriteLocked(Reading{});
  state_.store(static_cast<uint8_t>(state), std::memory_order_release);
}

void FrameClock::Detach() {
  const std::lock_guard<std::mutex> lock(writer_mu_);
  if (state_.load(std::memory_order_acquire) !=
      static_cast<uint8_t>(State::kLive)) {
    return;
  }
  WriteLocked(Reading{});
  state_.store(static_cast<uint8_t>(State::kNoSource),
               std::memory_order_release);
}

void FrameClock::Publish(const Reading& reading) {
  const std::lock_guard<std::mutex> lock(writer_mu_);
  if (state_.load(std::memory_order_acquire) !=
      static_cast<uint8_t>(State::kLive)) {
    return;  // detached between the provider's check and here
  }
  WriteLocked(reading);
}

FrameClock::State FrameClock::Read(Reading* out) const {
  const auto state = static_cast<State>(state_.load(std::memory_order_acquire));
  if (state != State::kLive || out == nullptr) {
    return state;
  }
  // A writer holds the sequence odd for four relaxed stores, so a reader that
  // finds it odd or moved is retrying against a few nanoseconds of work.
  for (int attempt = 0; attempt < 64; ++attempt) {
    const uint32_t before = seq_.load(std::memory_order_acquire);
    if ((before & 1u) != 0) {
      continue;
    }
    Reading reading;
    reading.vblank_ns = vblank_ns_.load(std::memory_order_relaxed);
    reading.period_ns = period_ns_.load(std::memory_order_relaxed);
    reading.hand_out_ns = hand_out_ns_.load(std::memory_order_relaxed);
    reading.paced = paced_.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (seq_.load(std::memory_order_relaxed) == before) {
      *out = reading;
      return state;
    }
  }
  return State::kNoSource;
}

}  // namespace ivi
