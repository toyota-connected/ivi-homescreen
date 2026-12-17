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
#include <mutex>
#include <vector>

// Completion target for one DRM PAGE_FLIP_EVENT. Every atomic/legacy commit
// passes its sink as the flip's user_data; the card's single page-flip handler
// routes the event back to the exact committer by calling OnFlipEvent(). This
// lets several compositors (one per output) share one backend's flip
// reader even though a v2 flip event carries no CRTC id -- each flip returns to
// whoever armed it, identified only by the pointer it registered.
class IFlipSink {
 public:
  virtual ~IFlipSink() = default;
  // @p sequence is the CRTC's vblank counter at the flip; @p tv_sec/@p tv_usec
  // the CLOCK_MONOTONIC time it took effect.
  virtual void OnFlipEvent(unsigned int sequence,
                           unsigned int tv_sec,
                           unsigned int tv_usec) = 0;
};

// The sinks a flip event may still be delivered to. The kernel hands back
// whatever pointer the commit carried, whether or not its sink still exists: a
// sink that gave up waiting on a lost event, or one being destroyed while a
// reader is still in its handler, would otherwise be called after it is freed.
//
// A sink is added once it is fully built and removed before anything it frees.
// Dispatch() holds the lock for the whole call, so Remove() also waits out a
// handler already running. A handler must not add or remove a sink.
//
// A late event for a removed sink whose address has since been reused reaches
// the new sink. It needs a lost event first, and the new sink treats it as an
// early flip completion.
class FlipSinks {
 public:
  static void Add(IFlipSink* sink) {
    const std::lock_guard<std::mutex> lock(mu());
    live().push_back(sink);
  }
  static void Remove(IFlipSink* sink) {
    const std::lock_guard<std::mutex> lock(mu());
    auto& l = live();
    l.erase(std::remove(l.begin(), l.end(), sink), l.end());
  }
  // False when @p user_data names no live sink: the event is dropped.
  static bool Dispatch(void* user_data,
                       const unsigned int sequence,
                       const unsigned int tv_sec,
                       const unsigned int tv_usec) {
    const std::lock_guard<std::mutex> lock(mu());
    const auto& l = live();
    const auto it = std::find(l.begin(), l.end(), user_data);
    if (it == l.end()) {
      return false;
    }
    (*it)->OnFlipEvent(sequence, tv_sec, tv_usec);
    return true;
  }

 private:
  static std::mutex& mu() {
    static std::mutex m;
    return m;
  }
  // A handful at most: the backend, and two per output.
  static std::vector<IFlipSink*>& live() {
    static std::vector<IFlipSink*> v;
    return v;
  }
};
