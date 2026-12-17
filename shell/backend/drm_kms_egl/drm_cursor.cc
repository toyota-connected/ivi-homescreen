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

#include "backend/drm_kms_egl/drm_cursor.h"
#include "logging/logging.h"

#include <xf86drm.h>
#include <xf86drmMode.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <drm-cxx/core/device.hpp>
#include <drm-cxx/core/property_store.hpp>
#include <drm-cxx/cursor/cursor.hpp>
#include <drm-cxx/cursor/renderer.hpp>
#include <drm-cxx/cursor/theme.hpp>
#include <drm-cxx/modeset/atomic.hpp>

#include "logging.h"

namespace homescreen {
namespace {

// XCURSOR_SIZE convention is 24 logical px; GNOME/KDE default to 32.
// 24 keeps the sprite small enough that DPI scaling stays in the 64–
// 256 buffer window on every panel we ship.
constexpr uint32_t kBaseLogicalSize = 24;

struct CursorSizing {
  uint32_t sprite{0};
  uint32_t buffer{0};
};

// Per-output HiDPI cursor sizing. Lifted from drm-cxx's
// examples/common/cursor_size.hpp — that header lives under examples/
// and isn't on the public include path.
//
// Sprite = libxcursor target size; buffer = what the kernel cursor
// plane actually scans out (must be at least 64, then snapped to power
// of two for amdgpu DC).
CursorSizing SizingFor(const int fd,
                       const uint32_t connector_id,
                       const drmModeModeInfo& mode,
                       const uint64_t cap_w) {
  uint32_t mm_w = 0;
  if (auto* c = drmModeGetConnector(fd, connector_id); c != nullptr) {
    mm_w = c->mmWidth;
    drmModeFreeConnector(c);
  }

  uint32_t scale = 1;
  if (mm_w != 0 && mode.hdisplay != 0) {
    const double dpi =
        static_cast<double>(mode.hdisplay) * 25.4 / static_cast<double>(mm_w);
    const long stepped = std::lround(dpi / 96.0);
    if (stepped > 1) {
      scale = static_cast<uint32_t>(stepped);
    }
  }

  // Defensive cap: a pathological EDID (mm_w = 1) could otherwise blow
  // scale up and feed a huge target_size to libxcursor.
  constexpr uint32_t kMaxSprite = 256;
  uint32_t sprite = kBaseLogicalSize * scale;
  if (sprite > kMaxSprite) {
    sprite = kMaxSprite;
  }
  uint32_t buffer = 64;
  while (buffer < sprite) {
    buffer *= 2;
  }
  if (cap_w != 0 && buffer > cap_w) {
    buffer = static_cast<uint32_t>(cap_w);
  }
  return {sprite, buffer};
}

const char* PlanePathName(const drm::cursor::PlanePath path) {
  switch (path) {
    case drm::cursor::PlanePath::kAtomicCursor:
      return "atomic-cursor";
    case drm::cursor::PlanePath::kAtomicOverlay:
      return "atomic-overlay";
    case drm::cursor::PlanePath::kLegacy:
      return "legacy";
  }
  return "?";
}

}  // namespace

struct DrmCursor::Impl {
  drm::cursor::Renderer renderer;
  int letterbox_x{0};
  int letterbox_y{0};

  // Staged mode: the compositor drives the cursor plane via Stage()
  // instead of the cursor self-committing. desired_pos packs fb_x:fb_y
  // (set by the seat thread in SetPosition, read by the raster thread in
  // Stage); have_pos gates the first stage so the plane stays off until
  // the pointer first moves.
  bool staged{false};
  std::atomic<uint64_t> desired_pos{0};
  std::atomic<bool> have_pos{false};
  // A position SetPosition recorded that no Stage has taken yet.
  std::atomic<bool> dirty{false};
  // A Stage has reported the plane's first enable, so later ones need no
  // ALLOW_MODESET. Only read and written under the compositor's scene lock.
  bool enabled{false};
  // Staged mode: off the plane until Show() (the pointer is on another
  // output).
  std::atomic<bool> hidden{false};
  // FB_ID and CRTC_ID of the plane, for Stage() to take the sprite off it.
  drm::PropertyStore props;
  // Under listener_mtx: the compositor clears it as it goes, while the seat
  // thread may be calling it.
  std::mutex listener_mtx;
  std::function<void()> move_listener;

  // Sprite state. theme + theme_name + sprite_size let SetShape reload a named
  // cursor at runtime; pending_shape is written under shape_mtx by the platform
  // thread (SetShape) and consumed by the render thread (ApplyPendingShape).
  drm::cursor::Theme theme;
  std::string theme_name;
  uint32_t sprite_size{0};
  std::mutex shape_mtx;
  std::string pending_shape;
  bool shape_dirty{false};

  // A sprite the application supplied, queued the same way. Kept separate
  // from pending_shape rather than converted into one: there is no theme name
  // that means "these pixels", and whichever of the two was set last is the
  // one ApplyPendingShape builds.
  std::vector<uint32_t> pending_argb;
  uint32_t pending_argb_w{0};
  uint32_t pending_argb_h{0};
  int32_t pending_argb_hot_x{0};
  int32_t pending_argb_hot_y{0};
  bool image_dirty{false};

  Impl(drm::cursor::Renderer r,
       drm::cursor::Theme t,
       std::string tn,
       const uint32_t ss,
       const int lx,
       const int ly)
      : renderer(std::move(r)),
        letterbox_x(lx),
        letterbox_y(ly),
        theme(std::move(t)),
        theme_name(std::move(tn)),
        sprite_size(ss) {}
};

namespace {
constexpr uint64_t PackPos(const int fb_x, const int fb_y) {
  return (static_cast<uint64_t>(static_cast<uint32_t>(fb_x)) << 32) |
         static_cast<uint32_t>(fb_y);
}
}  // namespace

std::unique_ptr<DrmCursor> DrmCursor::Create(drm::Device& dev,
                                             const uint32_t crtc_id,
                                             const uint32_t connector_id,
                                             const drmModeModeInfo& mode,
                                             const uint32_t fb_w,
                                             const uint32_t fb_h,
                                             const int rotation_degrees,
                                             const std::string_view theme_name,
                                             const bool self_committing) {
  if (const char* gate = std::getenv("IVI_DRM_CURSOR");
      gate != nullptr && std::string_view(gate) == "0") {
    ihs::log::info("[DrmCursor] disabled via IVI_DRM_CURSOR=0");
    return nullptr;
  }

  // Cap. Defaults to 64 if the kernel doesn't report it; that's the
  // legacy floor and works on every driver. Some drivers return 0 from
  // a successful drmGetCap (vkms historically), so coerce that back to
  // 64 too so the buffer clamp doesn't accidentally floor to zero.
  uint64_t cap_w = 64;
  if (drmGetCap(dev.fd(), DRM_CAP_CURSOR_WIDTH, &cap_w) != 0 || cap_w == 0) {
    cap_w = 64;
  }

  const auto sizing = SizingFor(dev.fd(), connector_id, mode, cap_w);

  auto theme = drm::cursor::Theme::discover();
  if (!theme) {
    ihs::log::warn("[DrmCursor] no XCursor theme found ({}); no cursor sprite",
                   theme.error().message());
    return nullptr;
  }

  // theme_name (from global.cursor_theme) selects the XCursor theme; empty
  // falls back to $XCURSOR_THEME / "default" inside the resolver.
  auto cursor =
      drm::cursor::Cursor::load(*theme, "default", theme_name, sizing.sprite);
  if (!cursor) {
    ihs::log::warn("[DrmCursor] load 'default': {}; no cursor sprite",
                   cursor.error().message());
    return nullptr;
  }

  drm::cursor::RendererConfig rcfg;
  rcfg.crtc_id = crtc_id;
  rcfg.preferred_size = sizing.buffer;
  const char* const path_env = std::getenv("IVI_DRM_CURSOR");
  rcfg.prefer_legacy =
      self_committing &&
      !(path_env != nullptr && std::string_view(path_env) == "atomic");
  // IVI_DRM_CURSOR_PLANE=<plane id> puts the cursor on that plane (an
  // overlay, say), so the overlay path can be run on hardware that has a
  // cursor plane. Atomic commits then, whatever IVI_DRM_CURSOR says.
  if (const char* plane_env = std::getenv("IVI_DRM_CURSOR_PLANE");
      plane_env != nullptr) {
    char* end = nullptr;
    const unsigned long id = std::strtoul(plane_env, &end, 10);
    if (end != plane_env && *end == '\0' && id != 0 && id <= UINT32_MAX) {
      rcfg.forced_plane_id = static_cast<uint32_t>(id);
    } else {
      ihs::log::warn("[DrmCursor] IVI_DRM_CURSOR_PLANE={}: not a plane id",
                     plane_env);
    }
  }
  // drm-cxx's cursor Rotation runs opposite to the primary plane's
  // DRM_MODE_ROTATE_* (k270 on a 270 raster points the sprite "down"), so apply
  // the inverse here to keep the sprite visually aligned with the content.
  switch (rotation_degrees) {
    case 90:
      rcfg.rotation = drm::cursor::Rotation::k270;
      break;
    case 180:
      rcfg.rotation = drm::cursor::Rotation::k180;
      break;
    case 270:
      rcfg.rotation = drm::cursor::Rotation::k90;
      break;
    default:
      rcfg.rotation = drm::cursor::Rotation::k0;
      break;
  }
  auto renderer = drm::cursor::Renderer::create(dev, rcfg);
  if (!renderer) {
    // drmModeSetCursor has no rotation, so drm-cxx refuses a turned sprite on
    // the legacy path. Expected on a rotated display that has no atomic
    // cursor to offer: the backend's GL-composited cursor takes over.
    if (rotation_degrees != 0 && rcfg.prefer_legacy &&
        renderer.error() == std::errc::not_supported) {
      ihs::log::info(
          "[DrmCursor] the legacy cursor cannot be turned for --drm-rotation "
          "{}; no HW cursor sprite",
          rotation_degrees);
      return nullptr;
    }
    ihs::log::warn("[DrmCursor] renderer create: {}; no cursor sprite",
                   renderer.error().message());
    return nullptr;
  }
  if (auto r = renderer->set_cursor(std::move(*cursor)); !r) {
    ihs::log::warn("[DrmCursor] set_cursor: {}; no cursor sprite",
                   r.error().message());
    return nullptr;
  }

  // Do NOT commit move_to here. The CRTC is not ACTIVE yet —
  // SetInitialMode (legacy path) and the compositor's first atomic
  // commit (plane path) both run lazily on the first Present. A
  // cursor commit issued before that would EINVAL on every atomic
  // driver. The first real pointer motion arrives after the first
  // present, so by then the CRTC is live and Move()'s commit lands.

  // Letterbox offset for framed mode (fb smaller than CRTC mode):
  // pointer coordinates from the seat are in fb space; the sprite
  // needs to land at fb-pos + offset in CRTC space.
  const int letterbox_x =
      (static_cast<int>(mode.hdisplay) - static_cast<int>(fb_w)) / 2;
  const int letterbox_y =
      (static_cast<int>(mode.vdisplay) - static_cast<int>(fb_h)) / 2;

  ihs::log::info(
      "[DrmCursor] ready (sprite={}px buffer={}px path={} plane_id={} "
      "letterbox={},{})",
      sizing.sprite, sizing.buffer, PlanePathName(renderer->path()),
      renderer->plane_id(), letterbox_x, letterbox_y);

  auto impl = std::make_unique<Impl>(std::move(*renderer), std::move(*theme),
                                     std::string(theme_name), sizing.sprite,
                                     letterbox_x, letterbox_y);
  if (const uint32_t plane = impl->renderer.plane_id(); plane != 0) {
    (void)impl->props.cache_properties(dev.fd(), plane, DRM_MODE_OBJECT_PLANE);
  }
  return std::unique_ptr<DrmCursor>(new DrmCursor(std::move(impl)));
}

DrmCursor::DrmCursor(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
DrmCursor::~DrmCursor() = default;

uint32_t DrmCursor::plane_id() const {
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  if (!impl_) {
    return 0;
  }
  return impl_->renderer.reserved_plane_id();
}

void DrmCursor::Move(const int fb_x, const int fb_y) {
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  if (!impl_) {
    return;
  }
  ApplyPendingShape();
  const int crtc_x = fb_x + impl_->letterbox_x;
  const int crtc_y = fb_y + impl_->letterbox_y;
  if (auto r = impl_->renderer.move_to(crtc_x, crtc_y); !r) {
    ihs::log::warn("[DrmCursor] move_to({}, {}): {}", crtc_x, crtc_y,
                   r.error().message());
  }
}

void DrmCursor::SetStagedMode(const bool enabled) {
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  if (!impl_) {
    return;
  }
  impl_->staged = enabled;
}

bool DrmCursor::commits_atomically() const {
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  if (!impl_) {
    return false;
  }
  return impl_->renderer.path() != drm::cursor::PlanePath::kLegacy;
}

void DrmCursor::SetMoveListener(std::function<void()> listener) {
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  if (!impl_) {
    return;
  }
  const std::lock_guard<std::mutex> lock(impl_->listener_mtx);
  impl_->move_listener = std::move(listener);
}

bool DrmCursor::dirty() const {
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  if (!impl_) {
    return false;
  }
  return impl_->dirty.load(std::memory_order_acquire);
}

void DrmCursor::Hide() {
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  if (!impl_) {
    return;
  }
  // In staged mode the compositor drives the plane; a self-commit here would
  // race it, so its next commit carries the change, as it does a move.
  if (impl_->staged) {
    impl_->hidden.store(true, std::memory_order_release);
    MarkDirty();
    return;
  }
  if (auto r = impl_->renderer.hide(); !r) {
    ihs::log::warn("[DrmCursor] hide: {}", r.error().message());
  }
}

void DrmCursor::Show() {
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  if (!impl_) {
    return;
  }
  if (impl_->staged) {
    impl_->hidden.store(false, std::memory_order_release);
    MarkDirty();
    return;
  }
  if (auto r = impl_->renderer.show(); !r) {
    ihs::log::warn("[DrmCursor] show: {}", r.error().message());
  }
}

void DrmCursor::SetPosition(const int fb_x, const int fb_y) {
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  if (!impl_) {
    return;
  }
  if (!impl_->staged) {
    Move(fb_x, fb_y);  // legacy self-commit path (non-staging drivers)
    return;
  }
  impl_->desired_pos.store(PackPos(fb_x, fb_y), std::memory_order_release);
  impl_->have_pos.store(true, std::memory_order_release);
  MarkDirty();
}

void DrmCursor::MarkDirty() {
  impl_->dirty.store(true, std::memory_order_release);
  const std::lock_guard<std::mutex> lock(impl_->listener_mtx);
  if (impl_->move_listener) {
    impl_->move_listener();
  }
}

bool DrmCursor::Stage(drm::AtomicRequest& req, bool* const needs_modeset) {
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  if (!impl_) {
    return false;
  }
  ApplyPendingShape();
  if (needs_modeset != nullptr) {
    *needs_modeset = false;
  }
  if (!impl_->have_pos.load(std::memory_order_acquire)) {
    return false;  // no pointer motion yet — keep the cursor plane off
  }
  // Cleared before the position is read: a move after this sets it again,
  // so it is never lost between the read and the clear.
  impl_->dirty.store(false, std::memory_order_release);
  if (impl_->hidden.load(std::memory_order_acquire)) {
    return impl_->enabled && StageOff(req);
  }
  const uint64_t packed = impl_->desired_pos.load(std::memory_order_acquire);
  const int fb_x = static_cast<int32_t>(packed >> 32);
  const int fb_y = static_cast<int32_t>(packed & 0xffffffffU);
  const int crtc_x = fb_x + impl_->letterbox_x;
  const int crtc_y = fb_y + impl_->letterbox_y;
  bool first = false;
  if (auto r = impl_->renderer.stage(req, crtc_x, crtc_y, first); !r) {
    ihs::log::warn("[DrmCursor] stage({}, {}): {}", crtc_x, crtc_y,
                   r.error().message());
    impl_->dirty.store(true, std::memory_order_release);
    return false;
  }
  impl_->enabled = true;
  if (needs_modeset != nullptr) {
    *needs_modeset = first;
  }
  return true;
}

bool DrmCursor::StageOff(drm::AtomicRequest& req) {
  const uint32_t plane = impl_->renderer.plane_id();
  for (const char* name : {"FB_ID", "CRTC_ID"}) {
    const auto id = impl_->props.property_id(plane, name);
    if (!id || !req.add_property(plane, *id, 0)) {
      ihs::log::warn("[DrmCursor] hide: plane {} {}", plane, name);
      return false;
    }
  }
  return true;
}

bool DrmCursor::StageEnabled(drm::AtomicRequest& req) {
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  if (!impl_) {
    return false;
  }
  if (!impl_->enabled) {
    return false;
  }
  return Stage(req, nullptr);
}

bool DrmCursor::SetShape(const char* const xcursor_name) {
  if (xcursor_name == nullptr) {
    // "none": the HW cursor's visibility is gated by pointer motion, not the
    // sprite, so leave the current sprite in place.
    return true;
  }
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  last_shape_.assign(xcursor_name);
  last_argb_.clear();
  if (!impl_) {
    return true;
  }
  const std::lock_guard<std::mutex> lock(impl_->shape_mtx);
  impl_->pending_shape.assign(xcursor_name);
  impl_->shape_dirty = true;
  return true;
}

bool DrmCursor::SetImage(const uint32_t* const argb,
                         const uint32_t width,
                         const uint32_t height,
                         const int32_t hot_x,
                         const int32_t hot_y) {
  if (argb == nullptr || width == 0 || height == 0) {
    return false;
  }
  const auto count = static_cast<size_t>(width) * height;
  std::vector<uint32_t> copy(argb, argb + count);
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  last_argb_ = copy;
  last_argb_w_ = width;
  last_argb_h_ = height;
  last_argb_hot_x_ = hot_x;
  last_argb_hot_y_ = hot_y;
  if (!impl_) {
    return true;
  }
  const std::lock_guard<std::mutex> lock(impl_->shape_mtx);
  impl_->pending_argb = std::move(copy);
  impl_->pending_argb_w = width;
  impl_->pending_argb_h = height;
  impl_->pending_argb_hot_x = hot_x;
  impl_->pending_argb_hot_y = hot_y;
  impl_->image_dirty = true;
  // A queued theme shape would otherwise be applied after this one and
  // silently undo it.
  impl_->shape_dirty = false;
  return true;
}

void DrmCursor::Detach() {
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  impl_.reset();
}

void DrmCursor::Attach(DrmCursor& fresh) {
  const std::lock_guard<std::recursive_mutex> guard(impl_mu_);
  {
    const std::lock_guard<std::recursive_mutex> other(fresh.impl_mu_);
    impl_ = std::move(fresh.impl_);
  }
  if (!last_argb_.empty()) {
    const std::vector<uint32_t> argb = last_argb_;
    (void)SetImage(argb.data(), last_argb_w_, last_argb_h_, last_argb_hot_x_,
                   last_argb_hot_y_);
  } else if (!last_shape_.empty()) {
    const std::string shape = last_shape_;
    (void)SetShape(shape.c_str());
  }
}

void DrmCursor::ApplyPendingShape() {
  std::string name;
  std::vector<uint32_t> argb;
  uint32_t argb_w = 0;
  uint32_t argb_h = 0;
  int32_t argb_hot_x = 0;
  int32_t argb_hot_y = 0;
  {
    const std::lock_guard<std::mutex> lock(impl_->shape_mtx);
    if (impl_->image_dirty) {
      argb = std::move(impl_->pending_argb);
      impl_->pending_argb.clear();
      argb_w = impl_->pending_argb_w;
      argb_h = impl_->pending_argb_h;
      argb_hot_x = impl_->pending_argb_hot_x;
      argb_hot_y = impl_->pending_argb_hot_y;
      impl_->image_dirty = false;
    } else if (impl_->shape_dirty) {
      name = impl_->pending_shape;
      impl_->shape_dirty = false;
    } else {
      return;
    }
  }

  if (!argb.empty()) {
    auto cursor = drm::cursor::Cursor::from_argb(
        drm::span<const uint32_t>(argb.data(), argb.size()), argb_w, argb_h,
        argb_hot_x, argb_hot_y);
    if (!cursor) {
      ihs::log::warn("[DrmCursor] from_argb {}x{}: {}; keeping current sprite",
                     argb_w, argb_h, cursor.error().message());
      return;
    }
    if (auto r = impl_->renderer.set_cursor(std::move(*cursor)); !r) {
      ihs::log::warn("[DrmCursor] set_cursor (custom image): {}",
                     r.error().message());
    }
    return;
  }
  auto cursor = drm::cursor::Cursor::load(impl_->theme, name, impl_->theme_name,
                                          impl_->sprite_size);
  if (!cursor) {
    ihs::log::warn("[DrmCursor] load '{}': {}; keeping current sprite", name,
                   cursor.error().message());
    return;
  }
  if (auto r = impl_->renderer.set_cursor(std::move(*cursor)); !r) {
    ihs::log::warn("[DrmCursor] set_cursor '{}': {}", name,
                   r.error().message());
  }
}

}  // namespace homescreen
