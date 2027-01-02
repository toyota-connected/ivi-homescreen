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

// How long a frame took to draw where its last part, the composite, waits for
// the frame ahead to be shown: that wait does not count, only what the GPU
// still had to do for the scene after it.  The scene is drawn from start_ns,
// the CPU is done with it at end_ns and the GPU at scene_done_ns; the composite
// starts at waited_ns and the GPU is done with it at done_ns.  0 when a time is
// not known.
[[nodiscard]] constexpr uint64_t DrawnAroundWaitNs(const uint64_t start_ns,
                                                   const uint64_t end_ns,
                                                   const uint64_t scene_done_ns,
                                                   const uint64_t waited_ns,
                                                   const uint64_t done_ns) {
  if (start_ns == 0 || scene_done_ns == 0 || done_ns == 0 ||
      end_ns < start_ns) {
    return 0;
  }
  const uint64_t scene_end = std::max(end_ns, scene_done_ns);
  const uint64_t composite_start = std::max(waited_ns, scene_end);
  return scene_end - start_ns +
         (done_ns > composite_start ? done_ns - composite_start : 0);
}

// When to leave a frame out so that Flutter stops running a frame behind.
//
// A frame that misses its vblank does not hold the next one back, so the
// display keeps its rate.  Each frame then waits for the one before it to be
// shown, for as long as they keep coming, and what is on screen is a refresh
// older than it has to be.  Leaving one frame out ends that, but only where
// frames fit in a refresh with room to spare: one that just fits misses again,
// and costs a frame each time.
class LateFrameCatchUp {
 public:
  // Frames that fit, in a row, before the first one is left out; doubled each
  // time up to the most, and back to the first after that many in step.
  static constexpr uint32_t kFewest = 15;
  static constexpr uint32_t kMost = 960;
  // The part of a refresh a frame may take, from the start of its drawing to
  // the GPU being done.  The rest is for building it and for the commit.
  static constexpr uint64_t kFitsPercent = 60;
  // Frames too slow to catch up with, in a row, before only every so many is
  // still timed.
  static constexpr uint32_t kGiveUp = 60;
  static constexpr uint32_t kProbe = 30;

  // For each frame that is behind, where timing it costs something: whether to.
  // Where frames do not fit, every one of them stays behind, and would pay for
  // a time that changes nothing.  One that fits has the next ones timed again.
  // OnFrame is still called for a frame that was not timed, with 0.
  [[nodiscard]] bool WantsTime() {
    if (misses_ < kGiveUp) {
      untimed_ = 0;
      return true;
    }
    if (++untimed_ < kProbe) {
      return false;
    }
    untimed_ = 0;
    return true;
  }

  // For each frame: whether it was ready before the one ahead was shown, how
  // long it took to draw (0 = not known), and the refresh period.  True when
  // the next frame should be left out.
  bool OnFrame(const bool behind,
               const uint64_t drawn_ns,
               const uint64_t period_ns) {
    if (!behind) {
      fits_ = 0;
      misses_ = 0;
      if (in_step_ < kMost && ++in_step_ == kMost) {
        wanted_ = kFewest;
      }
      return false;
    }
    in_step_ = 0;
    if (drawn_ns == 0 || drawn_ns > period_ns * kFitsPercent / 100) {
      fits_ = 0;
      misses_ = std::min(misses_ + 1, kGiveUp);
      return false;
    }
    misses_ = 0;
    if (++fits_ < wanted_) {
      return false;
    }
    fits_ = 0;
    wanted_ = std::min(wanted_ * 2, kMost);
    return true;
  }

 private:
  uint32_t fits_{0};
  uint32_t wanted_{kFewest};
  uint32_t in_step_{0};
  uint32_t misses_{0};
  uint32_t untimed_{0};
};
