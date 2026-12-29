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

#include <algorithm>
#include <cstdint>
#include <utility>

// Decides when the frame queue is worth its delay.  A queued frame lets Flutter
// go on while the one before still waits for its flip, which gives many more
// frames per second on one device and scene and none on the next, but up to a
// frame more delay.  Which it is depends on how the CPU, the GPU and the
// refresh fall together, so this tries it: where frames miss the display's
// rate it turns the queue on for a window and off for another, and keeps it if
// frames came clearly faster than both before and after.  A scene that keeps up
// with the display never queues.
//
// One thread only.  Times are nanoseconds on one monotonic clock.
class FrameQueueGovernor {
 public:
  // Frames and time a mean is taken over, and the frames around a switch that
  // are left out of it.
  static constexpr uint32_t kWindowFrames = 45;
  static constexpr uint64_t kWindowNs = 750'000'000;
  static constexpr uint32_t kSettleFrames = 6;
  // Longer than this between two frames, and the app was idle.
  static constexpr uint64_t kIdleNs = 300'000'000;
  // The queue is kept if frames take at most this much of their time without.
  static constexpr uint64_t kKeepPercent = 93;
  // How long a refusal and a keep stand, doubled each time up to the longest.
  static constexpr uint64_t kShortestNs = 4'000'000'000;
  static constexpr uint64_t kLongestNs = 64'000'000'000;
  // Windows in a row that keep up with the display before both start over.
  static constexpr uint32_t kCalmWindows = 8;

  explicit FrameQueueGovernor(const uint64_t period_ns)
      : period_ns_(period_ns) {}

  // The display's refresh changed: what was learned at the old one is void.
  void SetPeriodNs(const uint64_t period_ns) {
    if (period_ns != period_ns_) {
      *this = FrameQueueGovernor(period_ns);
    }
  }

  // A frame is presented at @p now_ns, before it waits for anything.  @p plain:
  // it is one the queue can take.  @p held: the flip ahead of it is still
  // pending.  Returns whether to queue from this frame on.
  bool OnPresent(const uint64_t now_ns, const bool plain, const bool held) {
    const uint64_t last = last_ns_;
    last_ns_ = now_ns;
    if (!plain || period_ns_ == 0 || last == 0 || now_ns < last ||
        now_ns - last > kIdleNs) {
      StartWindow();
      return on();
    }
    if (settle_ > 0) {
      --settle_;
      return on();
    }
    ++frames_;
    held_ += held ? 1 : 0;
    sum_ns_ += now_ns - last;
    if (frames_ >= kWindowFrames && sum_ns_ >= kWindowNs) {
      Judge(now_ns, sum_ns_ / frames_, held_ * 4 >= frames_);
      StartWindow();
    }
    return on();
  }

  [[nodiscard]] bool on() const {
    return state_ == State::kTrial || state_ == State::kOn;
  }
  // Whether it is off with no verdict pending, unlike between a trial and one.
  [[nodiscard]] bool off() const { return state_ == State::kOff; }
  // Whether the queue is only being tried.
  [[nodiscard]] bool trying() const { return state_ == State::kTrial; }

 private:
  enum class State : uint8_t { kOff, kTrial, kCheck, kOn };

  static bool Near(const uint64_t a, const uint64_t b, const uint64_t percent) {
    return std::max(a, b) - std::min(a, b) <= b * percent / 100;
  }

  void StartWindow() {
    frames_ = 0;
    held_ = 0;
    sum_ns_ = 0;
  }

  void Switch(const State to) {
    state_ = to;
    settle_ = kSettleFrames;
  }

  void Refuse(const uint64_t now_ns) {
    retry_at_ns_ = now_ns + refuse_ns_;
    refuse_ns_ = std::min(refuse_ns_ * 2, kLongestNs);
    Switch(State::kOff);
  }

  void Judge(const uint64_t now_ns, const uint64_t mean_ns, const bool held) {
    switch (state_) {
      case State::kOff:
        // An app that draws at a lower rate of its own does not wait for flips.
        if (!held || mean_ns * 10 <= period_ns_ * 11) {
          if (++calm_ >= kCalmWindows) {
            hold_ns_ = kShortestNs;
            refuse_ns_ = kShortestNs;
          }
          return;
        }
        calm_ = 0;
        if (now_ns < retry_at_ns_) {
          return;
        }
        // Two windows that agree: one taken as an app starts or a scene changes
        // is slow for a while, and the queue would get the credit for the rest.
        if (!Near(mean_ns, std::exchange(without_ns_, mean_ns), 5)) {
          return;
        }
        Switch(State::kTrial);
        return;
      case State::kTrial:
        kept_ns_ = mean_ns;
        if (mean_ns * 100 <= without_ns_ * kKeepPercent) {
          Switch(State::kCheck);
        } else {
          Refuse(now_ns);
        }
        return;
      case State::kCheck:
        // Clocks go up and down with the load, and the scene moves on.  Where
        // frames are as fast without the queue now, it was not the queue.
        if (kept_ns_ * 100 <= mean_ns * kKeepPercent) {
          release_at_ns_ = now_ns + hold_ns_;
          hold_ns_ = std::min(hold_ns_ * 2, kLongestNs);
          Switch(State::kOn);
        } else {
          Refuse(now_ns);
        }
        return;
      case State::kOn: {
        // Another scene, or one that may keep up without: one window without
        // the queue tells.  Of another scene, two windows that agree first.
        const bool steady = Near(mean_ns, std::exchange(with_ns_, mean_ns), 5);
        if (now_ns >= release_at_ns_ &&
            (mean_ns * 100 <= period_ns_ * 103 ||
             (steady && !Near(mean_ns, kept_ns_, 25)))) {
          kept_ns_ = mean_ns;
          Switch(State::kCheck);
        }
        return;
      }
    }
  }

  uint64_t period_ns_;
  State state_{State::kOff};
  uint64_t last_ns_{0};
  // The window being measured.
  uint32_t settle_{0};
  uint32_t frames_{0};
  uint32_t held_{0};
  uint64_t sum_ns_{0};
  // The mean before a trial, the last one while the queue is kept, and the
  // one it is or may be kept for.
  uint64_t without_ns_{0};
  uint64_t with_ns_{0};
  uint64_t kept_ns_{0};
  uint64_t retry_at_ns_{0};
  uint64_t release_at_ns_{0};
  uint64_t refuse_ns_{kShortestNs};
  uint64_t hold_ns_{kShortestNs};
  uint32_t calm_{0};
};
