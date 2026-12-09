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

ViewFrameClocks& ViewFrameClocks::Instance() {
  // Leaked on purpose, as FrameClock is.
  static auto* clocks = new ViewFrameClocks();
  return *clocks;
}

void ViewFrameClocks::WriteLocked(Slot& slot,
                                  const int64_t view_id,
                                  const uint64_t vblank_ns,
                                  const uint32_t period_ns) {
  const uint32_t seq = slot.seq.load(std::memory_order_relaxed);
  slot.seq.store(seq + 1, std::memory_order_relaxed);  // odd: write in progress
  std::atomic_thread_fence(std::memory_order_release);
  slot.view_id.store(view_id, std::memory_order_relaxed);
  slot.vblank_ns.store(vblank_ns, std::memory_order_relaxed);
  slot.period_ns.store(period_ns, std::memory_order_relaxed);
  slot.seq.store(seq + 2, std::memory_order_release);
}

void ViewFrameClocks::Track(const int64_t view_id) {
  if (view_id <= 0) {
    return;
  }
  const std::lock_guard<std::mutex> lock(writer_mu_);
  Slot* free_slot = nullptr;
  for (Slot& slot : slots_) {
    const int64_t holder = slot.view_id.load(std::memory_order_relaxed);
    if (holder == view_id) {
      return;
    }
    if (holder == kFree && free_slot == nullptr) {
      free_slot = &slot;
    }
  }
  if (free_slot != nullptr) {
    WriteLocked(*free_slot, view_id, 0, 0);
  }
}

void ViewFrameClocks::Publish(const int64_t view_id,
                              const uint64_t vblank_ns,
                              const uint32_t period_ns) {
  if (view_id <= 0 || vblank_ns == 0 || period_ns == 0) {
    return;
  }
  const std::lock_guard<std::mutex> lock(writer_mu_);
  for (Slot& slot : slots_) {
    if (slot.view_id.load(std::memory_order_relaxed) == view_id) {
      WriteLocked(slot, view_id, vblank_ns, period_ns);
      return;
    }
  }
}

void ViewFrameClocks::Forget(const int64_t view_id) {
  const std::lock_guard<std::mutex> lock(writer_mu_);
  for (Slot& slot : slots_) {
    if (slot.view_id.load(std::memory_order_relaxed) == view_id) {
      WriteLocked(slot, kFree, 0, 0);
    }
  }
}

void ViewFrameClocks::Clear() {
  const std::lock_guard<std::mutex> lock(writer_mu_);
  for (Slot& slot : slots_) {
    if (slot.view_id.load(std::memory_order_relaxed) != kFree) {
      WriteLocked(slot, kFree, 0, 0);
    }
  }
}

bool ViewFrameClocks::Read(const int64_t view_id, Reading* out) const {
  if (view_id <= 0 || out == nullptr) {
    return false;
  }
  for (const Slot& slot : slots_) {
    // Retries as FrameClock::Read does; a slot another view holds, or one
    // being freed, is skipped.
    for (int attempt = 0; attempt < 64; ++attempt) {
      const uint32_t before = slot.seq.load(std::memory_order_acquire);
      if ((before & 1u) != 0) {
        continue;
      }
      const int64_t holder = slot.view_id.load(std::memory_order_relaxed);
      Reading reading;
      reading.vblank_ns = slot.vblank_ns.load(std::memory_order_relaxed);
      reading.period_ns = slot.period_ns.load(std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_acquire);
      if (slot.seq.load(std::memory_order_relaxed) != before) {
        continue;
      }
      if (holder != view_id) {
        break;  // a consistent read of another view's slot
      }
      if (reading.vblank_ns == 0) {
        return false;  // tracked, and nothing reported yet
      }
      *out = reading;
      return true;
    }
  }
  return false;
}

}  // namespace ivi
