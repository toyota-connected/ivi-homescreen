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

#include "display/cursor_sprite.h"

#include <array>
#include <cstring>
#include <ctime>
#include <utility>

#ifdef HAVE_DRM_CURSOR
#include <drm-cxx/cursor/cursor.hpp>
#include <drm-cxx/cursor/theme.hpp>
#endif

namespace homescreen {

namespace {

// Classic left-pointer arrow, 12x19 (same sprite as the software backend's
// SoftwareCursor). 'o' = black outline, 'X' = white fill, space = transparent.
// Hotspot is the tip at (0, 0). Each row is exactly kCursorW characters.
constexpr uint32_t kCursorW = 12;
constexpr uint32_t kCursorH = 19;
constexpr std::array<const char*, kCursorH> kArrow = {
    "o           ", "oo          ", "oXo         ", "oXXo        ",
    "oXXXo       ", "oXXXXo      ", "oXXXXXo     ", "oXXXXXXo    ",
    "oXXXXXXXo   ", "oXXXXXXXXo  ", "oXXXXXoooooo", "oXXoXXo     ",
    "oXo oXXo    ", "oo  oXXo    ", "o    oXXo   ", "     oXXo   ",
    "      oXXo  ", "      oXXo  ", "       oo   ",
};

uint64_t MonotonicNs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
         static_cast<uint64_t>(ts.tv_nsec);
}

// drm::cursor frames and ICursorShapeSink both carry premultiplied 0xAARRGGBB;
// the sprite is premultiplied [R,G,B,A] bytes.
std::vector<uint8_t> ToRgba(const uint32_t* argb, const size_t count) {
  std::vector<uint8_t> rgba(count * 4);
  for (size_t i = 0; i < count; ++i) {
    const uint32_t px = argb[i];
    rgba[i * 4 + 0] = static_cast<uint8_t>((px >> 16) & 0xFF);
    rgba[i * 4 + 1] = static_cast<uint8_t>((px >> 8) & 0xFF);
    rgba[i * 4 + 2] = static_cast<uint8_t>(px & 0xFF);
    rgba[i * 4 + 3] = static_cast<uint8_t>((px >> 24) & 0xFF);
  }
  return rgba;
}

}  // namespace

CursorSprite::CursorSprite(const uint64_t idle_hide_ns)
    : w_(kCursorW), h_(kCursorH), idle_hide_ns_(idle_hide_ns) {
  // Build the premultiplied RGBA8888 sprite. The fill/outline colors are
  // already opaque, so premultiplication is a no-op on them; transparent
  // texels are all-zero.
  rgba_.assign(static_cast<size_t>(w_) * h_ * 4, 0);
  for (uint32_t row = 0; row < h_; ++row) {
    const char* line = kArrow[row];
    const size_t len = std::strlen(line);
    for (uint32_t col = 0; col < w_; ++col) {
      const char c = col < len ? line[col] : ' ';
      uint8_t v = 0;
      uint8_t a = 0;
      if (c == 'X') {  // opaque white fill
        v = a = 0xFF;
      } else if (c == 'o') {  // opaque black outline
        a = 0xFF;
      }
      uint8_t* px = rgba_.data() + (static_cast<size_t>(row) * w_ + col) * 4;
      px[0] = px[1] = px[2] = v;
      px[3] = a;
    }
  }
}

void CursorSprite::SetPosition(const int32_t x, const int32_t y) {
  x_.store(x, std::memory_order_relaxed);
  y_.store(y, std::memory_order_relaxed);
  if (idle_hide_ns_ != 0) {
    last_motion_ns_.store(MonotonicNs(), std::memory_order_relaxed);
  }
  away_.store(false, std::memory_order_release);
  visible_.store(true, std::memory_order_release);
}

bool CursorSprite::Visible() const {
  if (!visible_.load(std::memory_order_acquire) ||
      away_.load(std::memory_order_acquire)) {
    return false;
  }
  return idle_hide_ns_ == 0 ||
         MonotonicNs() - last_motion_ns_.load(std::memory_order_relaxed) <
             idle_hide_ns_;
}

bool CursorSprite::SetShape(const char* const xcursor_name) {
#ifdef HAVE_DRM_CURSOR
  if (xcursor_name == nullptr) {
    SetVisible(false);
    return true;
  }
  // XCURSOR_SIZE convention is 24 logical px; the theme resolver scales to the
  // nearest available size.
  constexpr uint32_t kThemeLogicalSize = 24;
  static auto theme = drm::cursor::Theme::discover();
  if (!theme) {
    return false;
  }
  auto cursor =
      drm::cursor::Cursor::load(*theme, xcursor_name, {}, kThemeLogicalSize);
  if (!cursor) {
    return false;
  }
  const auto& f = cursor->first();
  Queue(ToRgba(f.pixels.data(), static_cast<size_t>(f.width) * f.height),
        f.width, f.height, f.xhot, f.yhot);
  SetVisible(true);
  return true;
#else
  (void)xcursor_name;
  return false;
#endif
}

bool CursorSprite::SetImage(const uint32_t* const argb,
                            const uint32_t width,
                            const uint32_t height,
                            const int32_t hot_x,
                            const int32_t hot_y) {
  if (argb == nullptr || width == 0 || height == 0) {
    return false;
  }
  Queue(ToRgba(argb, static_cast<size_t>(width) * height), width, height, hot_x,
        hot_y);
  SetVisible(true);
  return true;
}

void CursorSprite::Queue(std::vector<uint8_t> rgba,
                         const uint32_t width,
                         const uint32_t height,
                         const int32_t hot_x,
                         const int32_t hot_y) {
  const std::lock_guard<std::mutex> lock(shape_mtx_);
  pending_rgba_ = std::move(rgba);
  pending_w_ = width;
  pending_h_ = height;
  pending_hot_x_ = hot_x;
  pending_hot_y_ = hot_y;
  shape_dirty_ = true;
}

bool CursorSprite::ApplyPendingShape() {
  const std::lock_guard<std::mutex> lock(shape_mtx_);
  if (!shape_dirty_) {
    return false;
  }
  rgba_ = std::move(pending_rgba_);
  w_ = pending_w_;
  h_ = pending_h_;
  hot_x_ = pending_hot_x_;
  hot_y_ = pending_hot_y_;
  // Themed cursors are full-size; drop the integer upscale that only exists to
  // make the tiny embedded fallback arrow visible.
  scale_ = 1;
  shape_dirty_ = false;
  return true;
}

}  // namespace homescreen
