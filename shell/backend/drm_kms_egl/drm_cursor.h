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

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <xf86drmMode.h>

#include "display/icursor_shape_sink.h"

namespace drm {
class Device;
class AtomicRequest;
}  // namespace drm

namespace homescreen {

// KMS hardware cursor wrapping drm::cursor::Renderer.
//
// Wayland compositors give the shell a pointer cursor for free; the
// bare-DRM path doesn't, so a held trackpad / mouse on a head unit
// produces FlutterPointerEvents with no on-screen sprite. DrmCursor
// fixes that by loading the system "default" arrow at startup, picking
// a per-output DPI-scaled size, and committing it on the CRTC's cursor
// plane (atomic on modern drivers, drmModeSetCursor on legacy).
//
// Sized once at creation from the connector's mmWidth + active mode;
// hot-plug rebinding is a future pass. Owned by DrmBackend (which has
// the device, crtc_id, connector_id, and mode at probe time);
// DrmDisplay/DrmSeat are handed a raw pointer for the seat-thread
// HandlePointerMotion path.
//
// Single-thread by ownership: Move/SetPosition/Stage must be called from the
// seat dispatch / raster thread; in staged mode the compositor calls Stage
// with its scene lock held, which is what serializes it. The compositor's
// atomic commits race harmlessly against the cursor's own atomic commits at the
// kernel boundary (the kernel serializes), but the Renderer itself is not
// thread-safe. SetShape is the exception: it is called from the platform
// thread (ActivateSystemCursor) and only records the requested shape under a
// lock; the sprite swap is applied on the render-owning thread at the next
// Stage()/Move().
class DrmCursor final : public ICursorShapeSink {
 public:
  // Construct the cursor on the given CRTC for the active mode.
  // `fb_w` / `fb_h` are the framebuffer dimensions the seat clamps the
  // pointer against (== DrmBackend::width()/height()). When framed mode
  // is in effect (fb < mode), Move() adds the letterbox offset so the
  // sprite lands inside the visible content, not in the top-left
  // letterbox region.
  //
  // Loads the system "default" arrow cursor and binds it to a cursor
  // plane (or legacy drmModeSetCursor), but does NOT issue any atomic
  // commit before the first Move() — a commit before the compositor
  // brings the CRTC ACTIVE would EINVAL on every atomic driver.
  //
  // Returns nullptr on any failure (no XCursor theme installed, no
  // suitable plane, drm-cxx built without DRM_CXX_CURSOR, etc.) or
  // when disabled via IVI_DRM_CURSOR=0 — non-fatal: the shell continues
  // without an on-screen cursor.
  // self_committing: the cursor commits its own moves (SetPosition), rather
  // than being staged into the compositor's commit. It then drives the CRTC's
  // cursor plane through the legacy cursor ioctls, which the kernel runs as
  // async plane updates: a blocking atomic commit per move contends with the
  // scanout's flips (on vc4 the display dropped to a third of its rate while
  // the pointer moved). IVI_DRM_CURSOR=atomic keeps atomic commits.
  // rotation_degrees (0|90|180|270) rotates the sprite to match a rotated
  // scanout. The drm-cxx cursor Renderer drives the plane's rotation property
  // when present, else pre-rotates the pixels + hotspot in software (amdgpu's
  // cursor plane is rotate-0 only, so it takes the software path).
  static std::unique_ptr<DrmCursor> Create(drm::Device& dev,
                                           uint32_t crtc_id,
                                           uint32_t connector_id,
                                           const drmModeModeInfo& mode,
                                           uint32_t fb_w,
                                           uint32_t fb_h,
                                           int rotation_degrees = 0,
                                           std::string_view theme_name = {},
                                           bool self_committing = true);

  DrmCursor(const DrmCursor&) = delete;
  DrmCursor& operator=(const DrmCursor&) = delete;
  ~DrmCursor() override;

  // Move the sprite. Coordinates are in framebuffer space (i.e. the
  // same range the seat clamps pointer events to); the letterbox
  // offset captured at Create is applied internally so the sprite
  // lands in the visible content even in framed mode. Issues an
  // atomic commit on the cursor plane (or drmModeMoveCursor on the
  // legacy path). Failures are logged at warn level and otherwise
  // ignored — the pointer remains usable in Flutter even if the
  // sprite stalls.
  void Move(int fb_x, int fb_y);

  // ICursorShapeSink: retarget the sprite to an XCursor name (resolved against
  // the theme picked at Create). Records the request under a lock and returns
  // true; the actual Cursor::load + Renderer::set_cursor runs on the next
  // Stage()/Move() (the render-owning thread). A null name is a no-op for the
  // HW cursor (visibility is gated by pointer motion, not the sprite).
  bool SetShape(const char* xcursor_name) override;

  // ICursorShapeSink: the sprite from the application's own pixels, rather
  // than a theme shape. Premultiplied ARGB8888, as drm::cursor carries it, so
  // the frame goes to Cursor::from_argb unconverted. Recorded under the same
  // lock as SetShape and applied on the render-owning thread; the last of the
  // two to be called wins.
  //
  // The sprite may be smaller than the cursor plane: the drm-cxx Renderer
  // centers it into the plane buffer and carries the hotspot with it.
  bool SetImage(const uint32_t* argb,
                uint32_t width,
                uint32_t height,
                int32_t hot_x,
                int32_t hot_y) override;

  // Enable staged mode. In staged mode the cursor plane is driven by the
  // compositor via Stage() instead of self-committing: each move rides the
  // compositor's next commit, or one of the cursor's own when no frame is
  // coming (DrmCompositor::SetCursor). Used where a separate cursor commit
  // per move contends with the compositor's flips -- nvidia-drm, and any
  // cursor not on the legacy path (commits_atomically). Must be set before
  // the first SetPosition.
  void SetStagedMode(bool enabled);

  // True when Move() makes a blocking atomic commit -- an overlay, or the
  // cursor plane driven atomically -- rather than the legacy ioctls' async
  // update. One such commit per move costs the scanout vblanks, so such a
  // cursor is staged.
  [[nodiscard]] bool commits_atomically() const;

  // Staged mode: called by SetPosition, on the seat thread, once it has
  // recorded a position, so the compositor can commit it when no frame is
  // coming to carry it. Set before the first SetPosition; an empty one,
  // set from any thread, means no call into the old one follows.
  void SetMoveListener(std::function<void()> listener);

  // Staged mode: a position recorded since the last Stage().
  [[nodiscard]] bool dirty() const;

  // Record the desired pointer position in framebuffer coordinates. In
  // staged mode this only stores the position (an atomic, no DRM commit)
  // for the compositor's next Stage() to apply; otherwise it forwards to
  // Move(). Safe to call from the seat dispatch thread.
  void SetPosition(int fb_x, int fb_y);

  // Write the cursor plane state (FB_ID, CRTC, position) into the
  // compositor's AtomicRequest so the cursor rides the same atomic flip.
  // Returns false when there is no pending position yet (cursor not shown)
  // or staging fails. On success, *needs_modeset (when non-null) reports
  // whether the plane's first enable requires DRM_MODE_ATOMIC_ALLOW_MODESET
  // — the caller must then commit that frame blocking. Drives the
  // non-thread-safe drm-cxx Renderer, so call only from the raster
  // (compositor commit) thread.
  [[nodiscard]] bool Stage(drm::AtomicRequest& req, bool* needs_modeset);

  // Stage() for a commit that cannot carry the first plane-enable's
  // ALLOW_MODESET (LayerScene's commit hook): false, staging nothing, until
  // the plane has been enabled by a commit that could.
  [[nodiscard]] bool StageEnabled(drm::AtomicRequest& req);

  // Detach / re-attach the sprite from its cursor plane without destroying
  // state, so a multi-display seat can show exactly one cursor: hide the
  // sprite on the display the pointer left, show it on the one it entered.
  // Hide() commits FB_ID/CRTC_ID = 0; Show() re-commits at the last position.
  // Both are no-ops if already in the requested state. In staged mode the
  // compositor's next commit, or one of the cursor's own, carries the change.
  // Seat dispatch thread only.
  void Hide();
  void Show();

  // The DRM plane the cursor occupies, for the compositor to reserve so its
  // scene allocator doesn't disable it every commit: the cursor plane, the
  // overlay taken on a CRTC without one, or the cursor plane the legacy
  // ioctls drive. 0 when there is none to name (legacy on a driver without a
  // cursor plane). Fixed for the cursor's lifetime.
  [[nodiscard]] uint32_t plane_id() const;

  // For a cursor on a card that is given up and taken again (#1035), while the
  // seat keeps its pointer to it. Detach() frees what is on the card, before
  // its fd closes; until Attach() the calls above do nothing. Attach() takes
  // over @p fresh, made on the card as it is now, with the sprite last set.
  void Detach();
  void Attach(DrmCursor& fresh);

 private:
  struct Impl;
  // Guards impl_ itself: Detach() runs on the platform thread while the seat
  // thread may be moving the cursor. Recursive: SetPosition() calls Move().
  mutable std::recursive_mutex impl_mu_;
  std::unique_ptr<Impl> impl_;  // null while detached
  // What SetShape() or SetImage() last asked for, for Attach().
  std::string last_shape_;
  std::vector<uint32_t> last_argb_;
  uint32_t last_argb_w_ = 0;
  uint32_t last_argb_h_ = 0;
  int32_t last_argb_hot_x_ = 0;
  int32_t last_argb_hot_y_ = 0;

  // Apply a pending SetShape() or SetImage() request on the render-owning
  // thread. Called at the head of Stage()/Move(); no-op when nothing is
  // queued.
  void ApplyPendingShape();

  // Staged mode: there is something for the next Stage() to take.
  void MarkDirty();
  // Stage() while hidden: the plane off.
  [[nodiscard]] bool StageOff(drm::AtomicRequest& req);

  explicit DrmCursor(std::unique_ptr<Impl> impl);
};

}  // namespace homescreen
