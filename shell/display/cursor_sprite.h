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

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#include "display/icursor_shape_sink.h"
#include "input/cursor_position_sink.h"

namespace homescreen {

// The sprite and placement of a cursor the backend composites into the frame
// itself, for a display controller with no plane to put one on: GlCursor
// (drm_kms_egl) and VulkanCursor (drm_kms_vulkan) draw it, this holds it.
//
// Starts as a small embedded arrow (premultiplied RGBA, no libxcursor
// dependency). SetShape() and SetImage() queue a new sprite; the drawing
// thread takes it with ApplyPendingShape().
//
// Threading: SetPosition()/SetVisible() are called from the seat's input
// thread (atomics). SetShape()/SetImage() are called from the platform thread
// and only queue under a lock. Everything else runs on the drawing thread.
class CursorSprite : public ICursorPositionSink, public ICursorShapeSink {
 public:
  ~CursorSprite() override = default;

  CursorSprite(const CursorSprite&) = delete;
  CursorSprite& operator=(const CursorSprite&) = delete;

  // Input thread. Coordinates are render/viewport pixels; the hotspot is
  // subtracted when drawn. Marks the cursor visible.
  void SetPosition(int32_t x, int32_t y) override;

  // Input thread. Kept apart from SetVisible(), which the application's shape
  // changes drive: one of those must not bring the cursor back to an output
  // the pointer has left.
  void Hide() override { away_.store(true, std::memory_order_release); }

  void SetVisible(bool visible) {
    visible_.store(visible, std::memory_order_release);
  }

  // ICursorShapeSink: retarget the sprite to an XCursor name from the system
  // theme. A null name hides the cursor. False when no theme is available
  // (HAVE_DRM_CURSOR off) or the shape could not be loaded; the current
  // sprite then stays.
  bool SetShape(const char* xcursor_name) override;

  // ICursorShapeSink: the sprite from the application's own pixels,
  // premultiplied ARGB8888.
  bool SetImage(const uint32_t* argb,
                uint32_t width,
                uint32_t height,
                int32_t hot_x,
                int32_t hot_y) override;

 protected:
  // @p idle_hide_ns: hide after that long without pointer motion (0: never).
  // A composited cursor costs a draw on every frame it shows; hiding an idle
  // one stops that.
  explicit CursorSprite(uint64_t idle_hide_ns = 0);

  // Drawing thread: whether to draw this frame.
  [[nodiscard]] bool Visible() const;

  // Drawing thread: take a queued SetShape()/SetImage() into the fields
  // below. True when the sprite changed.
  bool ApplyPendingShape();

  // Sprite: premultiplied RGBA8888 bytes [R,G,B,A], row-major, w_ * h_ texels.
  std::vector<uint8_t> rgba_;
  uint32_t w_{0};
  uint32_t h_{0};
  int32_t hot_x_{0};
  int32_t hot_y_{0};
  // Integer upscale so the 12x19 embedded arrow is visible at 1080p; 1 for a
  // themed or application sprite, which is full size.
  uint32_t scale_{2};

  std::atomic<int32_t> x_{0};
  std::atomic<int32_t> y_{0};

 private:
  void Queue(std::vector<uint8_t> rgba,
             uint32_t width,
             uint32_t height,
             int32_t hot_x,
             int32_t hot_y);

  const uint64_t idle_hide_ns_;
  std::atomic<bool> visible_{false};
  std::atomic<bool> away_{false};
  std::atomic<uint64_t> last_motion_ns_{0};

  // SetShape()/SetImage() queue, filled on the platform thread under the
  // lock, taken by ApplyPendingShape() on the drawing thread.
  std::mutex shape_mtx_;
  std::vector<uint8_t> pending_rgba_;
  uint32_t pending_w_{0};
  uint32_t pending_h_{0};
  int32_t pending_hot_x_{0};
  int32_t pending_hot_y_{0};
  bool shape_dirty_{false};
};

}  // namespace homescreen
