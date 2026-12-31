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

#include <shell/platform/embedder/embedder.h>

namespace homescreen {

// What changed on screen since each buffer was last drawn, for the engine's
// partial repaint (FlutterOpenGLRendererConfig::populate_existing_damage).
// Raster thread only.
class DamageSince {
 public:
  // The part of @p buffer that must be drawn over, besides what the next frame
  // changes.  All of it for a buffer not known, or one that was asked about
  // and then not presented: the engine may have drawn half a frame there.
  FlutterRect Begin(const uint64_t buffer, const FlutterSize& size) {
    const FlutterRect all{0, 0, size.width, size.height};
    const auto it = since_.find(buffer);
    if (it == since_.end()) {
      return all;
    }
    const FlutterRect damage = it->second;
    since_.erase(it);
    return damage;
  }

  // @p buffer now holds the newest frame, which differs from the one before in
  // @p frame.
  void Presented(const uint64_t buffer, const FlutterRect& frame) {
    for (auto& [id, damage] : since_) {
      damage = Join(damage, frame);
    }
    since_[buffer] = FlutterRect{};
  }

  // The buffers are gone, or no longer hold what was drawn.
  void Clear() { since_.clear(); }

 private:
  static bool Empty(const FlutterRect& r) {
    return r.right <= r.left || r.bottom <= r.top;
  }
  static FlutterRect Join(const FlutterRect& a, const FlutterRect& b) {
    if (Empty(a)) {
      return b;
    }
    if (Empty(b)) {
      return a;
    }
    return {std::min(a.left, b.left), std::min(a.top, b.top),
            std::max(a.right, b.right), std::max(a.bottom, b.bottom)};
  }

  std::map<uint64_t, FlutterRect> since_;
};

}  // namespace homescreen
