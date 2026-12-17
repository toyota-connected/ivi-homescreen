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
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <drm-cxx/core/device.hpp>

#include "asio/executor_work_guard.hpp"
#include "asio/io_context.hpp"
#include "asio/posix/stream_descriptor.hpp"

#include <drm-cxx/display/hotplug_monitor.hpp>

#include "display/drm_output_provider.h"
#include "display/idisplay.h"
#include "input/iseat.h"
#include "input/view_input.h"
#include "input/wake_event_fd.h"

namespace homescreen {
class DrmCursor;
class ICursorPositionSink;
class ICursorShapeSink;
class DrmSession;
}  // namespace homescreen

class DrmDisplay final : public IDisplay {
 public:
  // @p device_path is the card this display's outputs are enumerated from (its
  // master domain); it is the same card the backend scans out to.
  // @p no_seat (--drm-no-seat / HOMESCREEN_DRM_NO_SEAT) skips opening a
  // libseat session entirely, forcing the backend's direct-open path. See
  // session().
  DrmDisplay(int32_t width,
             int32_t height,
             double refresh_rate_hz,
             std::string device_path,
             bool no_seat = false);

  // Why a display has, or has no, seat session. kLease: the lessor owns the
  // seat and the VT, and the lease fd is master already, so no session is
  // opened and --drm-no-seat's warning would be wrong (#1012).
  enum class SessionMode { kSeat, kNoSeat, kLease };

  // Tag for the adopted-fd construction path below.
  struct AdoptFd {};

  // wayland-leased-drm: build around a DRM fd we did not open — the master fd
  // from wp_drm_lease_v1.lease_fd. A tag rather than a subclass because
  // register_backends.cc casts to DrmDisplay*, so staying the same concrete
  // type keeps the DRM-EGL backend factory reusable as-is.
  //
  // Differs from the path above in four ways, all because the compositor —
  // not us — is the lessor:
  //   - the fd is already master over its leased object set, so there is no
  //     drmSetMaster and no foreground-VT guard (the compositor owns the VT);
  //   - teardown must NOT drmDropMaster: the lease is returned by destroying
  //     the wp_drm_lease_v1 object, which is @p fd_owner's job;
  //   - outputs are enumerated through the lease fd, whose resource view the
  //     kernel filters to the leased objects — re-opening the card by path
  //     would both show connectors we do not hold and require permissions a
  //     leased client may not have;
  //   - no libseat session is taken: the compositor already holds the session
  //     controller for this seat, so input falls back to direct evdev.
  //     There is deliberately no no_seat knob here — the answer
  //     is always "no seat".
  //
  // @p fd is borrowed: drm::Device::from_fd does not close it. @p fd_owner is
  // the opaque keep-alive that does own it (the LeaseHold) and must outlive
  // this display; it is held so the lease cannot be dropped while a backend is
  // still scanning out on the fd.
  //
  // @p connector_id is the leased connector the backend must drive. A lease may
  // contain more than one -- the requested set is only a suggestion and the
  // compositor picks the final set -- so a backend that instead takes "the
  // first connected connector" can light up the wrong panel and leave the
  // requested one dark. 0 falls back to that heuristic.
  //
  // @p revoked is polled by the backends' commit paths: once the lease is
  // revoked its KMS objects are gone from the fd's view and every commit naming
  // them fails, so frames are dropped rather than spraying ioctl errors
  // forever. Null = never gated.
  DrmDisplay(AdoptFd,
             int32_t width,
             int32_t height,
             double refresh_rate_hz,
             int fd,
             std::string device_path,
             std::shared_ptr<void> fd_owner,
             uint32_t connector_id,
             std::function<bool()> revoked);

  ~DrmDisplay() override;

  // True when built through the adopted-fd path (a DRM lease). Callers that
  // would otherwise assume this process is the master — VT guards, master
  // handoff, mode-object ownership — must branch on this.
  [[nodiscard]] bool adopted_fd() const { return adopted_fd_; }

  // The adopted fd's owner (the LeaseHold), for a backend that wants to hold it
  // too. Null on every non-adopted path. This display already outlives its
  // backends, so a backend taking a share is belt-and-braces rather than
  // required — but it makes the backend's own lifetime self-evident instead of
  // resting on an ordering invariant documented elsewhere.
  [[nodiscard]] std::shared_ptr<void> fd_owner() const { return fd_owner_; }

  // The leased connector the backend must drive; 0 on every non-adopted path
  // (and on a lease that named none), meaning "first connected with a mode".
  [[nodiscard]] uint32_t lease_connector_id() const {
    return lease_connector_id_;
  }

  // Revocation gate for the backends' commit paths; empty on every non-adopted
  // path, where there is no lease to lose. Copied by value into a backend, so
  // it must stay callable for that backend's lifetime -- it captures the
  // LeaseHold share, which fd_owner_ also holds.
  [[nodiscard]] std::function<bool()> lease_revoked() const {
    return lease_revoked_;
  }

  // Process-wide libseat session. Null when no seat backend is available
  // (no logind/seatd/builtin), when drm-cxx was built without libseat, or
  // when --drm-no-seat forced the direct-open path.
  // DrmBackend consults this to route its DRM device open through the
  // seat; when null, the backend falls back to direct open + the legacy
  // VT/master guards.
  /**
   * @brief Wire the App reactor that output callbacks must run on.
   *
   * Hotplug uevents arrive on the DrmSession's own dispatch thread, and
   * IOutputListener is contracted to run on the loop thread -- App's handler
   * walks its views and calls into backends, so it must not run concurrently
   * with the reactor. Installing the loop here is what lets the uevent be
   * marshalled onto it, and is also what enables hotplug reporting at all.
   *
   * Mirrors the Wayland Display's SetEventLoop; App calls both.
   */
  void SetEventLoop(asio::io_context& ioc);

  /**
   * @brief Report connector changes on another card too (#968).
   *
   * For a backend driving an output on @p device_path as well as on this
   * display's card. That card is rescanned on the same uevents, and what
   * changed is handed to the function SetOtherCardListener installed, with
   * the card, rather than to the output listener: connector names repeat
   * across cards, and these are not outputs a view binds to. Platform thread.
   */
  void WatchOtherCard(const std::string& device_path);
  using OtherCardFn = std::function<void(const std::string& device,
                                         homescreen::OutputEvent event,
                                         const homescreen::OutputInfo& output)>;
  using OtherCardRescanFn =
      std::function<void(const std::string& device,
                         const std::vector<homescreen::OutputInfo>& outputs)>;
  void SetOtherCardListener(OtherCardFn fn);
  // Called after every connector event, and when the session is back, with the
  // outputs of each other card, connected or not, changed or not: one whose
  // card could not be had when it came back is tried again then (#1035). App
  // reactor.
  void SetOtherCardRescanListener(OtherCardRescanFn fn);

  [[nodiscard]] homescreen::DrmSession* session() const {
    return session_.get();
  }

  // The card opened once and held master, shared by every backend that scans
  // out to this device (the device-context owns the master, not the per-view
  // backend). Acquired lazily on the first call: via the libseat session when
  // present, else a direct open + drmSetMaster behind the foreground-VT guard
  // (unless --drm-no-seat). Returns null when the card could not be opened or
  // master could not be taken (the caller fail-fasts). The pointee outlives the
  // backends (this display is shared and destroyed after them).
  [[nodiscard]] drm::Device* SharedDevice();

  // Whether a card fd the seat handed over is DRM master, with the refusal
  // logged when it is not. The seat is enabled by the time it hands a device
  // over, so an fd without master then means something outside the seat holds
  // the card: a compositor started on its own VT, say. Commits from such an fd
  // are refused or accepted and dropped, and no page-flip event ever comes
  // back, which leaves a shell that looks started and shows nothing.
  [[nodiscard]] static bool SeatDeviceHasMaster(int fd,
                                                const std::string& device_path);

  // drmModeEventContext.page_flip_handler signature. Each backend registers its
  // dispatcher (DrmBackend::UnifiedPageFlipHandler) here; user_data carries the
  // committing backend, so a single reader on the shared fd routes every flip.
  using PageFlipHandler = void (*)(int fd,
                                   unsigned int sequence,
                                   unsigned int tv_sec,
                                   unsigned int tv_usec,
                                   void* user_data);

  // Register the flip dispatcher (idempotent; all backends on a card share one
  // dispatcher that routes by user_data). Must be set before StartFlipReader.
  void SetFlipHandler(PageFlipHandler handler);

  // Start the per-card PAGE_FLIP_EVENT reader: a dedicated thread + io_context
  // that is the single reader of the shared fd (DRM's one-reader-per-fd rule),
  // draining flips and dispatching each to its backend off the rasterizer /
  // platform thread. Idempotent; a no-op until SharedDevice + SetFlipHandler.
  void StartFlipReader();

  // Actively drain any ready PAGE_FLIP_EVENT(s). The card's reader thread is
  // the normal drainer, but under heavy raster load (e.g. software GL on a
  // GPU-less board) that unprioritized thread can be CPU-starved and miss a
  // flip's completion within a backend's wait window -- leaving the flip
  // pending so the next drmModePageFlip returns EBUSY. The backend's
  // WaitForPendingFlip calls this so the thread that submitted the flip drains
  // its own completion, immune to reader-thread scheduling. Serialized with the
  // reader via a mutex, so the fd is never read by two threads at once.
  // @p timeout_ms > 0 blocks up to that long waiting for an event; 0 polls
  // without blocking. Returns true if at least one event was handled.
  bool DrainReadyFlips(int timeout_ms);

  // Wake a raster thread parked in DrainReadyFlips. Call wherever the flag it
  // waits on is cleared: the event it was waiting for is gone, so nothing will
  // make the fd readable again and its poll would otherwise run the full
  // budget (#367). Safe from any thread; a no-op in degraded mode.
  void WakeFlipDrain() const;

  // Per-card plane coordination: overlay/cursor planes on a card may be valid
  // for several CRTCs, so independent per-view backends would otherwise pick
  // the same one and collide. A backend records the planes it owns here; the
  // next backend on the card excludes them from its own selection.
  void ReservePlanes(const std::vector<uint32_t>& planes);
  [[nodiscard]] std::vector<uint32_t> ReservedPlanes() const;

  void StartEvents() override;
  void StopEvents() override;
  [[nodiscard]] int PollEvents() override { return 0; }

  // Gate the input seat. When false, StartEvents() does not start the seat, so
  // libinput never opens /dev/input/event*. Default true. The leased factory
  // sets it false when a host Wayland session is present (wayland-leased-drm
  // has no wl_surface, so its evdev reads would duplicate input into both this
  // process and the session compositor). Must be called before StartEvents().
  void SetInputEnabled(bool enabled) { input_enabled_ = enabled; }

  void SetViewControllerState(
      FlutterDesktopViewControllerState* state) override;

  // Forward the DRM hardware cursor to the seat thread so pointer
  // events move the on-screen sprite. nullptr is safe and disables
  // the sprite (used during teardown before DrmBackend destroys the
  // DrmCursor it owns).
  void SetCursor(homescreen::DrmCursor* cursor);

  // Forward the composited cursor sink (the EGL backend's GlCursor, used when
  // there's no HW cursor plane) to the seat. nullptr is safe.
  void SetGlCursor(homescreen::ICursorPositionSink* sink);

  // Register the active cursor (HW DrmCursor or GL-composited GlCursor) so
  // ActivateSystemCursor can retarget its sprite. nullptr disables the
  // retargeting (e.g. during teardown). The pointee is owned by DrmBackend.
  void SetCursorShapeSink(homescreen::ICursorShapeSink* sink);

  // Forward the scanout rotation to the seat so the HW cursor sprite is
  // transformed from render space into panel space (0|90|180|270).
  void SetCursorRotation(int32_t degrees);

  // Forward per-device relative-pointer transforms to the seat
  // ("<name>=<rot>[,flip-x][,flip-y]"; see DrmSeat::SetInputTransforms).
  void SetInputTransforms(const std::vector<std::string>& specs);

  // Position this view's render surface in the combined pointer space (from
  // [view.output] x/y). When several views share this display's seat (multiple
  // displays on one DRM card), each declares its placement so the pointer
  // moves between them as laid out. See DrmSeat::SetRegionLayout.
  void SetRegionLayout(int32_t x, int32_t y);

  // Bind a touch panel (libinput device-name substring) to this view so its
  // touches route here instead of the primary view. See
  // DrmSeat::SetRegionTouchDevice.
  void SetRegionTouchDevice(const std::string& name);

  // Route input to an additional output of the view under construction, and
  // show the cursor there. Call after the view's own setters, with
  // SetCursorShapeSink among them, and before SetViewControllerState.
  void AddViewInput(homescreen::ViewInput input);

  void OnViewOutputChanged(
      const FlutterDesktopViewControllerState* state,
      int64_t view_id,
      std::optional<std::pair<int32_t, int32_t>> extent) override;

  // Update the seat's cursor clamping rectangle to match the actual
  // backend framebuffer size. App::MakeDisplay constructs DrmDisplay
  // with the config's view.width/height (defaults 1024x768) — but
  // when `-f` is passed the backend FB is promoted to the full mode
  // dimensions. FlutterView calls this after DrmBackend::Create
  // resolves the real width/height so cursor motion clamps to the
  // visible area rather than the stale config size.
  void SetViewportSize(int32_t width, int32_t height);

  [[nodiscard]] double GetRefreshRate(uint32_t /*index*/) const override {
    return refresh_rate_hz_;
  }
  [[nodiscard]] double GetMaxRefreshRate() const override {
    return refresh_rate_hz_;
  }
  [[nodiscard]] int32_t GetBufferScale(uint32_t /*index*/) const override {
    return 1;
  }
  [[nodiscard]] std::pair<int32_t, int32_t> GetVideoModeSize(
      uint32_t /*index*/) const override {
    return {width_, height_};
  }

  // The pointer from the application's own pixels, forwarded to whichever
  // cursor sink the backend registered: the hardware cursor plane when the
  // CRTC has one, else the GL-composited fallback. False when neither can.
  [[nodiscard]] bool SetCustomCursor(int32_t device,
                                     const std::vector<uint8_t>& pixels,
                                     int32_t width,
                                     int32_t height,
                                     int32_t hotspot_x,
                                     int32_t hotspot_y) override;

  [[nodiscard]] bool ClearCustomCursor(int32_t device) override;

  [[nodiscard]] bool ActivateSystemCursor(
      int32_t device,
      const std::string& kind) const override;

  [[nodiscard]] bool HasRepeatTimer() const override { return false; }

  // The card's connectors, enumerated as outputs (the master domain's output
  // set). Always non-null for a DRM display.
  [[nodiscard]] homescreen::IOutputProvider* GetOutputProvider() override {
    return &output_provider_;
  }

  // The resolved card this display owns. The backend reads it from here so the
  // display and its backend always scan out to / enumerate the same device.
  [[nodiscard]] const std::string& device_path() const { return device_path_; }

 private:
  DrmDisplay(SessionMode mode,
             int32_t width,
             int32_t height,
             double refresh_rate_hz,
             std::string device_path);

  int32_t width_;
  int32_t height_;
  double refresh_rate_hz_;
  FlutterDesktopViewControllerState* view_controller_state_ = nullptr;

  // The resolved card (e.g. "/dev/dri/card1"). Declared before output_provider_
  // so it can seed it.
  std::string device_path_;

  // --drm-no-seat: skip the foreground-VT guard on the direct-open path when
  // SharedDevice() falls back (no libseat session).
  bool no_seat_;

  // True when drm_dev_ wraps a borrowed fd (a DRM lease) rather than one this
  // display opened. Gates the master bookkeeping off: we never took master, so
  // the destructor must never drop it.
  bool adopted_fd_ = false;

  // Keeps the adopted fd's owner (the LeaseHold) alive for at least as long as
  // drm_dev_, which only borrows the fd — drm::Device::from_fd does not close
  // it. Declared BEFORE drm_dev_ so it is destroyed AFTER it: the Device must
  // go while its fd is still open. Opaque so this header stays free of the
  // lease client (the display only needs the fd to stay valid, not to know what
  // keeps it so). Null on every non-adopted path.
  std::shared_ptr<void> fd_owner_;

  // The leased connector to drive, and the lease's revocation gate. Both are
  // inert (0 / empty) on every non-adopted path. See the accessors.
  uint32_t lease_connector_id_ = 0;
  std::function<bool()> lease_revoked_;

  // Enumerates this card's connectors as outputs (libdrm only, no master).
  homescreen::DrmOutputProvider output_provider_;
  // The other cards WatchOtherCard named, and what reports their changes.
  struct OtherCard;
  std::vector<std::unique_ptr<OtherCard>> other_cards_;
  OtherCardFn other_card_fn_;
  OtherCardRescanFn other_card_rescan_fn_;
  // Look at every other card's connectors again and tell the two above.
  void RescanOtherCards();
  // The app reactor, once hotplug runs on it: a session resume posts a rescan
  // there, as a card cannot be taken while the session is away (#1035).
  std::atomic<asio::io_context*> app_ioc_{nullptr};
  // Expires with this, for a rescan still queued then.
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  // Connector hotplug, owned here rather than on DrmSession: the monitor is a
  // plain udev netlink socket and needs no seat, while the session is absent
  // on the direct-open path (--drm-no-seat) that headless and kiosk targets
  // use -- exactly where hotplug still has to work.
  std::optional<drm::display::HotplugMonitor> hotplug_;
  // Wraps hotplug_'s fd for the reactor. Owned by the monitor, so this must
  // release() -- never close() -- it on teardown.
  std::optional<asio::posix::stream_descriptor> hotplug_fd_;
  // Set by the uevent handler, read once after the drain: see ArmHotplugWait.
  bool hotplug_pending_{false};
  void ArmHotplugWait();

  // Active cursor sprite retargeting sink (set by FlutterView after the
  // backend creates its cursor). Owned by DrmBackend; null when no cursor.
  homescreen::ICursorShapeSink* shape_sink_ = nullptr;
  // The additional outputs' cursors, which take every shape the first does:
  // the pointer can be on any of them.
  std::vector<homescreen::ICursorShapeSink*> extra_shape_sinks_;

  // Seat session must outlive seat_ (DrmSeat's libinput_opener captures
  // into the session's internal state). Declare it first so it's
  // destroyed last.
  std::shared_ptr<homescreen::DrmSession> session_;
  // What this display installed on session_, removed when it goes.
  std::vector<uint64_t> session_handlers_;

  // Input source. Defaults to a libinput-backed DrmSeat; the polymorphism
  // is there so a Wayland-client + DRM-rendering configuration can swap in
  // a WaylandSeat without changing this class.
  std::unique_ptr<homescreen::ISeat> seat_;

  // When false, StartEvents() leaves seat_ unstarted so libinput never opens
  // input devices. See SetInputEnabled(). Default true (path-opened tiers read
  // input as before).
  bool input_enabled_ = true;

  // Arm the async_wait for the next PAGE_FLIP_EVENT; re-armed after every
  // drain.
  void ArmFlipRead();
  // Drain readable flip events on the reader thread (poll(0)+drmHandleEvent).
  void DrainFlip();
  // Shared body of DrainFlip/DrainReadyFlips. @use_waker adds flip_waker_ to
  // the poll set: only the raster path may consume a wake, or the reader could
  // swallow it and leave that thread parked -- the bug this fixes.
  bool DrainImpl(int timeout_ms, bool use_waker);
  // Serializes the fd drain between the reader thread (DrainFlip) and the
  // raster thread (DrainReadyFlips) so a PAGE_FLIP_EVENT is never read twice.
  std::mutex flip_drain_mu_;
  // Wakes a raster thread parked in DrainReadyFlips when the flip it waited on
  // was drained by the reader instead (#367). Only that path polls it.
  homescreen::input::WakeEventFd flip_waker_;
  // Stop + join the reader thread and detach the fd (drm_dev_ still owns it).
  void StopFlipReader();

  // The shared card + master (see SharedDevice). Declared last so it is
  // destroyed first -- master is dropped and the fd closed before the seat and
  // session tear down. drm::Device is RAII (closes the fd on destruction).
  std::optional<drm::Device> drm_dev_{};
  bool drm_master_ = false;  // true after this display took master on drm_dev_

  // Per-card PAGE_FLIP_EVENT reader. Its own thread + io_context so it is the
  // single reader of drm_dev_'s fd. flip_descriptor_ wraps the shared fd and is
  // released (not closed) on teardown -- drm_dev_ owns the fd.
  PageFlipHandler flip_handler_ = nullptr;
  std::unique_ptr<asio::io_context> flip_ioc_;
  std::optional<asio::executor_work_guard<asio::io_context::executor_type>>
      flip_work_;
  std::optional<asio::posix::stream_descriptor> flip_descriptor_;
  std::thread flip_thread_;
  bool flip_reader_running_ = false;

  // Planes claimed by the backends on this card (see ReservePlanes). Guarded
  // because ReservePlanes/ReservedPlanes could be called from per-view setup
  // paths on different threads.
  mutable std::mutex reserved_planes_mu_;
  std::vector<uint32_t> reserved_planes_;
};
