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
#include <map>
#include <set>

// Merges the keys of several keyboards into the one keyboard the engine
// knows.  Each seat has its own wl_keyboard, but the framework keeps one set
// of pressed keys and checks that a key goes down once and up once.  So a
// key held on two keyboards is sent down when the first presses it and up
// when the last lets go; what happens between is not sent.
//
// A source is whatever stands for one keyboard; only its address is used.
// Reactor thread only.
class KeyMerge {
 public:
  // A key event from @p source.  Returns whether it goes to the engine.
  bool Key(const void* source,
           const uint32_t key,
           const bool pressed,
           const bool repeat) {
    auto& mine = held_[source];
    const bool held_here = mine.count(key) != 0;
    if (pressed) {
      // Repeats come from one keyboard, the one that pressed the key first;
      // two would repeat it twice as fast.
      if (repeat || held_here) {
        return Owner(key) == source ||
               (Owner(key) == nullptr && !HeldElsewhere(source, key));
      }
      const bool first = !HeldElsewhere(source, key);
      mine.insert(key);
      if (first) {
        owner_[key] = source;
      }
      return first;
    }
    if (!held_here) {
      // A release whose press came before focus did.  Sent as before, unless
      // another keyboard holds the key down.
      return !HeldElsewhere(source, key);
    }
    mine.erase(key);
    if (!HeldElsewhere(source, key)) {
      owner_.erase(key);
      return true;
    }
    Handover(source, key);
    return false;
  }

  // @p source lost focus or went away.  Its keys are forgotten, as a lone
  // keyboard's are: the engine is not sent their releases.
  void Drop(const void* source) {
    const auto it = held_.find(source);
    if (it == held_.end()) {
      return;
    }
    const std::set<uint32_t> keys = std::move(it->second);
    held_.erase(it);
    for (const uint32_t key : keys) {
      if (!Held(key)) {
        owner_.erase(key);
      } else {
        Handover(source, key);
      }
    }
  }

  // Whether @p key is held on any keyboard.
  [[nodiscard]] bool Held(const uint32_t key) const {
    return std::any_of(held_.begin(), held_.end(),
                       [key](const auto& s) { return s.second.count(key); });
  }

 private:
  [[nodiscard]] bool HeldElsewhere(const void* source,
                                   const uint32_t key) const {
    return std::any_of(held_.begin(), held_.end(), [&](const auto& s) {
      return s.first != source && s.second.count(key) != 0;
    });
  }

  [[nodiscard]] const void* Owner(const uint32_t key) const {
    const auto it = owner_.find(key);
    return it != owner_.end() ? it->second : nullptr;
  }

  // The keyboard that repeated @p key let go of it; another still holding it
  // repeats it from now on.
  void Handover(const void* source, const uint32_t key) {
    if (Owner(key) != source) {
      return;
    }
    for (const auto& [other, keys] : held_) {
      if (other != source && keys.count(key) != 0) {
        owner_[key] = other;
        return;
      }
    }
    owner_.erase(key);
  }

  std::map<const void*, std::set<uint32_t>> held_;
  // The keyboard whose repeats of a key are sent.
  std::map<uint32_t, const void*> owner_;
};
