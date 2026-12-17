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
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "input/wake_event_fd.h"

#include <drm-cxx/display/hotplug_monitor.hpp>
#include <drm-cxx/input/seat.hpp>
#include <drm-cxx/session/seat.hpp>

namespace homescreen {

// Process-wide libseat holder. When constructed successfully, DrmBackend
// opens its DRM device via TakeDevice (revocable fd handed out by
// logind/seatd/builtin) and DrmSeat routes libinput's privileged
// /dev/input/event* opens through InputOpener(). A background thread
// services Seat::dispatch() so pause/resume callbacks fire without
// consumers having to integrate poll_fd() into their own event loops.
//
// Pause/resume is real: DrmBackend installs lifecycle handlers via
// SetLifecycleHandlers(), and the DRM device is taken with
// preserve_fd_across_resume so logind/seatd's capability-revoke leaves
// the fd integer valid across the round-trip. The consumer just halts
// commits while paused and re-attaches MODE_ID/ACTIVE on the next
// commit after resume. Until handlers are installed (early init, or
// when running without DrmBackend), the fallback is to raise SIGTERM
// so the process exits cleanly rather than wedging.
//
// Open() returns nullptr when no seat backend is available (no logind,
// no seatd, no permissions for builtin, or drm-cxx built without libseat
// support). Callers then fall back to opening DRM / input devices
// directly, with the pre-libseat guards (foreground-VT check,
// drmSetMaster) providing roughly the same activation guarantees the
// seat provider would. The SIGKILL-recovery reverse watchdog that used
// to back the fallback path has been removed; on a SIGKILL'd bare-TTY
// shell the VT may be stranded in K_OFF and the CRTC pointing at a
// freed BO until the next compositor reprograms — recover manually
// with `sudo kbd_mode -a` and a `chvt` round-trip.
class DrmSession {
 public:
  static std::unique_ptr<DrmSession> Open();

  // The process's session, opened on first use and shared by every display
  // after it (#968): a seat has one session controller, and a second
  // libseat client in one process is refused or never activated. Null when
  // Open() would be. Released when the last holder lets go.
  static std::shared_ptr<DrmSession> Shared();

  ~DrmSession();

  DrmSession(const DrmSession&) = delete;
  DrmSession& operator=(const DrmSession&) = delete;

  // Returns a revocable fd for `path`, or -1 on failure. Ownership stays
  // with libseat; do not ::close() the returned fd. Wrap in a drm::Device
  // via drm::Device::from_fd(). The fd is preserved across pause/resume
  // (logind/seatd revoke the master capability without invalidating the
  // fd integer), so callers can keep their per-fd state alive and just
  // re-modeset after OnResume.
  [[nodiscard]] int TakeDevice(const std::string& path);

  // Give back the device TakeDevice(@p path) opened as @p fd, and close it:
  // libseat leaves the fd to its client. Not from a pause or resume handler's
  // lock: those run with the seat held.
  void ReleaseDevice(const std::string& path, int fd);

  // Opener to hand to drm::input::Seat::open so libinput's
  // open_restricted/close_restricted route through libseat.
  [[nodiscard]] drm::input::InputDeviceOpener InputOpener();

  // Request a session switch (VT number; F1=1, F2=2, …). Routed through
  // libseat so it works in K_OFF where the kernel chord handler is bypassed.
  // Returns 0 on success, an errno on failure (notably ENOTSUP when this
  // build has no libseat backend).
  [[nodiscard]] int SwitchSession(int session_num);

  // Lifecycle handlers. Subscribers are typically DrmBackend (gates the
  // compositor + asks the engine to ScheduleFrame on resume) and
  // DrmSeat (libinput_suspend / libinput_resume so post-resume input
  // devices use fresh fds instead of pre-pause stale ones). Until at
  // least one pause handler is installed, the default behavior is to
  // raise SIGTERM on pause so an uninitialized process exits cleanly
  // rather than wedging. All handlers fire on the libseat dispatch
  // thread in registration order; they must do only fast, lock-friendly
  // work (set atomics, post to another thread). The fd passed to
  // resume handlers is the same fd as the initial TakeDevice
  // (preserve-fd contract).
  //
  // A session can hold several cards. Pause is the seat's, once; resume
  // comes once per device taken, with that device's path, so a handler acts
  // on the one it uses.
  //
  // Each Add returns an id for RemoveHandler, which a holder calls before it
  // goes: the session can outlive it.
  using HandlerId = uint64_t;
  using PauseFn = std::function<void()>;
  using ResumeFn = std::function<void(std::string_view path, int fd)>;
  HandlerId AddPauseHandler(PauseFn on_pause);
  HandlerId AddResumeHandler(ResumeFn on_resume);
  // Removes the handler with @p id, whatever kind it is. Once this returns
  // the handler is not running and will not run again, unless this is called
  // from inside a handler, on the dispatch thread.
  void RemoveHandler(HandlerId id);

  // Whether @p a and @p b name the same device node: the same path, or two
  // paths to one character device (a by-path link and the card node).
  [[nodiscard]] static bool SameDevice(std::string_view a, std::string_view b);

  // Install or replace a handler invoked on every DRM hotplug uevent
  // (connector plug/unplug). Fires on the dispatch thread, so the
  // handler must be thread-safe with respect to anything it touches.
  // No-op if the underlying HotplugMonitor failed to open or was
  // disabled via IVI_DRM_HOTPLUG=0.
  using HotplugHandler = std::function<void(const drm::display::HotplugEvent&)>;
  HandlerId AddHotplugHandler(HotplugHandler handler);

 private:
  explicit DrmSession(drm::session::Seat seat);
  void DispatchLoop();

  drm::session::Seat seat_;
  std::optional<drm::display::HotplugMonitor> hotplug_;
  std::mutex hotplug_handler_mu_;
  std::vector<std::pair<HandlerId, HotplugHandler>> hotplug_handlers_;
  // Lifecycle handler lists + their mutex. Guards installation racing
  // with the dispatch thread reading them inside the libseat trampoline.
  // The dispatch loop snapshots the lists under the mutex before
  // invoking, so handlers run lock-free (they may themselves call back
  // into DrmSession without re-entering this mutex).
  std::mutex lifecycle_mu_;
  std::vector<std::pair<HandlerId, PauseFn>> pause_handlers_;
  std::vector<std::pair<HandlerId, ResumeFn>> resume_handlers_;
  std::atomic<HandlerId> next_handler_id_{1};
  // Held while handlers run, so RemoveHandler can wait out one in flight.
  std::mutex dispatch_mu_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  // Breaks the dispatch loop out of its indefinite poll at teardown. Without
  // it the loop needs a timeout purely to re-check stop_, which costs a wakeup
  // several times a second on a system that is doing nothing.
  input::WakeEventFd waker_;
};

}  // namespace homescreen
