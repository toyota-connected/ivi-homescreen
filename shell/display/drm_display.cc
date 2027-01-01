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

#include "display/drm_display.h"
#include "logging/logging.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <linux/vt.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <drm-cxx/core/device.hpp>

#include "asio/error.hpp"
#include "asio/post.hpp"

#include "backend/drm_kms_egl/drm_session.h"
#include "cursor_kind.h"
#include "display/icursor_shape_sink.h"
#include "input/drm_seat.h"
#include "logging.h"

namespace {

std::shared_ptr<homescreen::DrmSession> OpenSessionOrLog(
    const DrmDisplay::SessionMode mode) {
  if (mode == DrmDisplay::SessionMode::kLease) {
    // The adopted-fd constructor logs the lease itself.
    return nullptr;
  }
  if (mode == DrmDisplay::SessionMode::kNoSeat) {
    ihs::log::warn(
        "[DrmDisplay] --drm-no-seat: bypassing libseat — the backend opens "
        "/dev/dri + input directly and self-acquires DRM master, skipping "
        "the foreground-VT guard. No VT-switch / pause-resume; you are "
        "responsible for ensuring nothing else holds the display.");
    return nullptr;
  }
  // Shared: every display in the process is one seat's session (#968).
  auto session = homescreen::DrmSession::Shared();
  if (!session) {
    ihs::log::info(
        "[DrmDisplay] no libseat backend available — falling back to "
        "direct /dev/dri open + legacy VT/master guards");
  } else {
    ihs::log::info("[DrmDisplay] libseat session active");
  }
  return session;
}

drm::input::InputDeviceOpener OpenerFrom(homescreen::DrmSession* session) {
  if (session == nullptr) {
    return {};
  }
  return session->InputOpener();
}

// Refuse to run unless our controlling terminal is the *foreground* VT on
// the kernel console. Rationale: drmSetMaster can succeed from a non-
// foreground VT (e.g. a terminal emulator, SSH, or an inactive text VT)
// when no compositor currently holds master, but the GPU keeps scanning
// out whatever the foreground VT owns. Atomic commits get silently
// accepted and no PAGE_FLIP_EVENT ever fires, so PresentLayers stalls on
// the next flip wait — the "master-acquired but black screen" pathology
// we kept hitting. Fail fast with an actionable message instead.
//
// Returns true if it's safe to proceed, false with a logged error if not.
// A missing /dev/tty0 (container / headless service) is not fatal —
// those cases are outside the scope of this check.
bool VerifyForegroundVt(const std::string& drm_device) {
  const int tty0 = ::open("/dev/tty0", O_RDONLY | O_CLOEXEC);
  if (tty0 < 0) {
    ihs::log::warn(
        "[DrmDisplay] open(/dev/tty0): {} — skipping foreground-VT check",
        std::strerror(errno));
    return true;
  }
  struct vt_stat vtstat{};
  const bool got_state = ::ioctl(tty0, VT_GETSTATE, &vtstat) == 0;
  const int vt_errno = errno;
  ::close(tty0);
  if (!got_state) {
    ihs::log::warn(
        "[DrmDisplay] VT_GETSTATE: {} — skipping foreground-VT check",
        std::strerror(vt_errno));
    return true;
  }
  const unsigned int active_vt = vtstat.v_active;

  // open("/dev/tty") redirects to the process's controlling terminal, so
  // calling open() against the special inode is the only way to acquire
  // an fd that *targets* the ctty rather than the /dev/tty special device
  // itself. ENXIO from open() means the process has no ctty at all (e.g.
  // a daemon without setsid + TIOCSCTTY).
  const int ctl_fd = ::open("/dev/tty", O_RDONLY | O_CLOEXEC | O_NOCTTY);
  if (ctl_fd < 0) {
    ihs::log::error(
        "[DrmDisplay] no controlling terminal (open /dev/tty: {}). Cannot "
        "drive {} without a foreground VT — switch to the active console "
        "(tty{}) and rerun.",
        std::strerror(errno), drm_device, active_vt);
    return false;
  }
  // fstat() of the resulting fd does NOT return the underlying tty's
  // device numbers — it returns /dev/tty's own (5, 0) inode metadata on
  // every Linux kernel from 4.x onward. TIOCGDEV is the canonical ioctl
  // for retrieving the actual tty device number from a /dev/tty fd;
  // available since Linux 2.6.18.
  unsigned int dev = 0;
  const int ioctl_rc = ::ioctl(ctl_fd, TIOCGDEV, &dev);
  const int ioctl_errno = errno;
  ::close(ctl_fd);
  if (ioctl_rc != 0) {
    ihs::log::error(
        "[DrmDisplay] TIOCGDEV(/dev/tty): {}. Cannot drive {} without "
        "a foreground VT — switch to the active console (tty{}) and rerun.",
        std::strerror(ioctl_errno), drm_device, active_vt);
    return false;
  }

  // TTY_MAJOR is 4 on Linux; /dev/ttyN lives at (4, N). Terminal emulators
  // and SSH sessions give /dev/tty a pts major (136+), which is precisely
  // the case we want to refuse.
  constexpr unsigned int kTtyMajor = 4;
  const unsigned int ctl_major = major(static_cast<dev_t>(dev));
  const unsigned int ctl_minor = minor(static_cast<dev_t>(dev));
  if (ctl_major != kTtyMajor) {
    ihs::log::error(
        "[DrmDisplay] controlling terminal is not a kernel VT "
        "(major={}, minor={}) — you're running from a terminal emulator or "
        "SSH. Active VT is tty{}. Switch to tty{} (Ctrl+Alt+F{}) and rerun, "
        "or `sudo systemctl isolate multi-user.target` first. Refusing to "
        "drive {}.",
        ctl_major, ctl_minor, active_vt, active_vt, active_vt, drm_device);
    return false;
  }
  if (ctl_minor != active_vt) {
    ihs::log::error(
        "[DrmDisplay] controlling VT is tty{} but foreground VT is tty{} — "
        "scanout goes to the foreground. Switch to tty{} (Ctrl+Alt+F{}) and "
        "rerun. Refusing to drive {}.",
        ctl_minor, active_vt, ctl_minor, ctl_minor, drm_device);
    return false;
  }
  ihs::log::info("[DrmDisplay] foreground VT check: on tty{} (active)",
                 active_vt);
  return true;
}

}  // namespace

// Forwards one other card's changes, with its path, to other_card_fn_.
struct DrmDisplay::OtherCard final : homescreen::IOutputListener {
  OtherCard(DrmDisplay* display, std::string path)
      : display(display), path(std::move(path)), provider(this->path) {}

  void OnOutputAdded(const homescreen::OutputInfo& output) override {
    Report(homescreen::OutputEvent::kAdded, output);
  }
  void OnOutputRemoved(const homescreen::OutputInfo& output) override {
    Report(homescreen::OutputEvent::kRemoved, output);
  }
  void OnOutputChanged(const homescreen::OutputInfo& output) override {
    Report(homescreen::OutputEvent::kChanged, output);
  }
  void Report(const homescreen::OutputEvent event,
              const homescreen::OutputInfo& output) const {
    if (display->other_card_fn_) {
      display->other_card_fn_(path, event, output);
    }
  }

  DrmDisplay* display;
  std::string path;
  homescreen::DrmOutputProvider provider;
};

DrmDisplay::DrmDisplay(int32_t width,
                       int32_t height,
                       double refresh_rate_hz,
                       std::string device_path,
                       bool no_seat)
    : DrmDisplay(no_seat ? SessionMode::kNoSeat : SessionMode::kSeat,
                 width,
                 height,
                 refresh_rate_hz,
                 std::move(device_path)) {}

DrmDisplay::DrmDisplay(SessionMode mode,
                       int32_t width,
                       int32_t height,
                       double refresh_rate_hz,
                       std::string device_path)
    : width_(width),
      height_(height),
      refresh_rate_hz_(refresh_rate_hz),
      device_path_(std::move(device_path)),
      no_seat_(mode != SessionMode::kSeat),
      output_provider_(device_path_),
      session_(OpenSessionOrLog(mode)),
      seat_(std::make_unique<homescreen::DrmSeat>(width,
                                                  height,
                                                  OpenerFrom(session_.get()))) {
  // Route Ctrl+Alt+F<n> through libseat. K_OFF (set inside DrmSeat) hides
  // the chord from the kernel keymap layer, so without this hook the
  // user has no way to leave the session short of remoting in and
  // running `chvt`. Only installed when both pieces exist — without a
  // libseat session there's no switch_session API to call.
  //
  // While we're here, also subscribe DrmSeat to session pause/resume
  // so libinput's evdev fds get suspended/resumed across the VT
  // round-trip. DrmBackend installs its own pair separately
  // (compositor pause + ScheduleFrame on resume).
  if (session_) {
    if (auto* drm_seat = dynamic_cast<homescreen::DrmSeat*>(seat_.get())) {
      homescreen::DrmSession* sess = session_.get();
      drm_seat->SetVtSwitchHandler([sess](int vt) -> bool {
        const int err = sess->SwitchSession(vt);
        if (err != 0) {
          ihs::log::warn("[DrmDisplay] SwitchSession({}) failed: {}", vt,
                         std::strerror(err));
          return false;
        }
        return true;
      });
      session_handlers_.push_back(session_->AddPauseHandler(
          [drm_seat]() { drm_seat->OnSessionPaused(); }));
      // Once per resume: when this display's card comes back.
      session_handlers_.push_back(session_->AddResumeHandler(
          [this, drm_seat, path = device_path_](const std::string_view device,
                                                int /*fd*/) {
            if (homescreen::DrmSession::SameDevice(device, path)) {
              drm_seat->OnSessionResumed();
              if (auto* ioc = app_ioc_.load(std::memory_order_acquire)) {
                asio::post(*ioc, [this, alive = std::weak_ptr<bool>(alive_)] {
                  if (!alive.expired()) {
                    RescanOtherCards();
                  }
                });
              }
            }
          }));
    }
  }
}

DrmDisplay::DrmDisplay(AdoptFd,
                       int32_t width,
                       int32_t height,
                       double refresh_rate_hz,
                       int fd,
                       std::string device_path,
                       std::shared_ptr<void> fd_owner,
                       uint32_t connector_id,
                       std::function<bool()> revoked)
    // Delegate for the width/height/seat wiring, but never with a session:
    // libseat's TakeControl would fight the compositor, which already holds the
    // session controller on the seat we are leasing from -- producing spurious
    // session errors on every leased startup. The compositor owns the VT and
    // the session; we own one connector. Input therefore comes from direct
    // evdev; see the desktop-host hazard that creates.
    : DrmDisplay(SessionMode::kLease,
                 width,
                 height,
                 refresh_rate_hz,
                 std::move(device_path)) {
  adopted_fd_ = true;
  fd_owner_ = std::move(fd_owner);
  lease_connector_id_ = connector_id;
  lease_revoked_ = std::move(revoked);

  // Adopt up front so SharedDevice() short-circuits: no libseat TakeDevice, no
  // direct open, no drmSetMaster, no foreground-VT guard. The lease fd is
  // already master over its object set by construction.
  //
  // from_fd borrows: the fd stays owned by fd_owner_ (the LeaseHold), which is
  // also what returns the lease. drm_master_ stays false so ~DrmDisplay does
  // not drmDropMaster a lease we never took master on -- returning it is the
  // lessor's business, driven by destroying the wp_drm_lease_v1 object.
  drm_dev_.emplace(drm::Device::from_fd(fd));

  // Enumerate outputs through the lease fd rather than by re-opening the card.
  // Two reasons, and both matter:
  //   - Scope: the kernel filters this fd to the leased objects, so the
  //     provider advertises exactly what we hold. Opening the card by path
  //     would show the whole card, and `[view.output]` would happily validate
  //     against a connector the compositor is still scanning out on.
  //   - Permission: a leased client uses a lease precisely because it may not
  //     be able to open /dev/dri/cardN at all. Opening by path would fail with
  //     EACCES on a locked-down target and a display holding a perfectly good
  //     lease would advertise no outputs.
  output_provider_.SetEnumerationFd(fd);

  if (drmModeRes* res = drmModeGetResources(fd); res != nullptr) {
    ihs::log::info(
        "[DrmDisplay] adopted lease fd on {}: {} leased connector(s)",
        device_path_, res->count_connectors);
    drmModeFreeResources(res);
  } else {
    // Enumeration failing on an fd we were just handed means the lease is
    // already dead (revoked between grant and here) or the fd is not a DRM
    // node. Nothing to disable -- the provider enumerates through this same fd
    // and will come back empty, which is the fail-closed answer -- but say so,
    // because "no outputs" otherwise looks like a config error.
    ihs::log::error(
        "[DrmDisplay] drmModeGetResources on the adopted lease fd failed: {}. "
        "The lease is dead or the fd is not a DRM node; this display will "
        "advertise no outputs.",
        std::strerror(errno));
  }
}

DrmDisplay::~DrmDisplay() {
  // The session can outlive this display: another one may share it.
  if (session_) {
    for (const auto id : session_handlers_) {
      session_->RemoveHandler(id);
    }
  }
  // Detach the hotplug descriptor before anything else. The fd belongs to the
  // HotplugMonitor, so release() it -- closing it here would leave the monitor
  // holding a stale fd, and asio would close it a second time. Cancel first so
  // no handler is left queued on a reactor that is going away.
  if (hotplug_fd_.has_value()) {
    std::error_code ec;
    hotplug_fd_->cancel(ec);
    (void)hotplug_fd_->release();
    hotplug_fd_.reset();
  }
  hotplug_.reset();

  // Stop the per-card flip reader first -- it runs its own thread and holds the
  // fd via flip_descriptor_, so it must be torn down before the fd is closed.
  StopFlipReader();
  // Drop master (and let drm_dev_'s destructor close the fd) once the backends
  // that scanned out through it are gone. This display is shared and destroyed
  // after them, so master is released last -- whoever takes over next (fbcon,
  // a getty, the next compositor) inherits a clean device.
  if (drm_master_ && drm_dev_.has_value()) {
    drmDropMaster(drm_dev_->fd());
    drm_master_ = false;
  }
}

drm::Device* DrmDisplay::SharedDevice() {
  if (drm_dev_.has_value()) {
    return &*drm_dev_;
  }

  if (session_ != nullptr) {
    // libseat path: the seat provider (logind/seatd/builtin) owns VT
    // activation and master handoff; TakeDevice returns a master-capable fd
    // while we hold the seat. No drmSetMaster, no foreground-VT guard.
    const int fd = session_->TakeDevice(device_path_);
    if (fd < 0) {
      ihs::log::error("[DrmDisplay] session take_device({}): failed",
                      device_path_);
      return nullptr;
    }
    if (!SeatDeviceHasMaster(fd, device_path_)) {
      return nullptr;
    }
    drm_dev_.emplace(drm::Device::from_fd(fd));
    // The seat opens the card so that this process need not be allowed to:
    // look at its outputs through the same fd.  It stays the same one across a
    // session switch (DrmSession::TakeDevice).
    output_provider_.SetEnumerationFd(fd);
    ihs::log::info("[DrmDisplay] opened {} via libseat (fd={})", device_path_,
                   fd);
  } else {
    // Fallback path: no seat backend (or --drm-no-seat). Refuse up-front if we
    // are not on the active VT, then open + take master directly.
    if (no_seat_) {
      ihs::log::warn(
          "[DrmDisplay] --drm-no-seat: skipping the foreground-VT guard on "
          "{}. If the screen stays black, another DRM master holds the device "
          "or scanout is owned by a different VT.",
          device_path_);
    } else if (!VerifyForegroundVt(device_path_)) {
      return nullptr;
    }

    auto dev = drm::Device::open(device_path_);
    if (!dev) {
      ihs::log::error("[DrmDisplay] open({}): {}", device_path_,
                      dev.error().message());
      return nullptr;
    }
    drm_dev_.emplace(std::move(*dev));

    // Atomic writes from a non-master fd are silently accepted by some drivers
    // (amdgpu) as no-ops, which presents as a blank panel with no
    // PAGE_FLIP_EVENT. Refuse to run without master.
    if (drmSetMaster(drm_dev_->fd()) != 0) {
      if (const int err = errno;
          err == EBUSY || err == EACCES || err == EPERM) {
        ihs::log::error(
            "[DrmDisplay] cannot acquire DRM master on {} ({}). Another "
            "display server (gdm / gnome-shell / sddm / Xorg / a Wayland "
            "compositor) is already holding the device. Stop it or run from a "
            "bare TTY (e.g. `sudo systemctl isolate multi-user.target`).",
            device_path_, std::strerror(err));
      } else {
        ihs::log::error("[DrmDisplay] drmSetMaster({}): {}", device_path_,
                        std::strerror(err));
      }
      drm_dev_.reset();
      return nullptr;
    }
    drm_master_ = true;
    ihs::log::info("[DrmDisplay] DRM master on {}", device_path_);
  }
  return &*drm_dev_;
}

bool DrmDisplay::SeatDeviceHasMaster(const int fd,
                                     const std::string& device_path) {
  if (drmIsMaster(fd) != 0) {
    return true;
  }
  ihs::log::error(
      "[DrmDisplay] the seat handed over {} without DRM master: another "
      "display server holds the device outside this seat (a compositor "
      "running on its own VT, for one). Nothing committed from here would "
      "reach the display. Stop it, or run this shell as its client "
      "(--backend wayland-egl / wayland-vulkan, or a DRM lease). Refusing to "
      "drive {}.",
      device_path, device_path);
  return false;
}

void DrmDisplay::SetFlipHandler(PageFlipHandler handler) {
  flip_handler_ = handler;
}

void DrmDisplay::StartFlipReader() {
  if (flip_reader_running_ || !drm_dev_.has_value() ||
      flip_handler_ == nullptr) {
    return;
  }
  flip_ioc_ = std::make_unique<asio::io_context>(ASIO_CONCURRENCY_HINT_1);
  flip_work_.emplace(asio::make_work_guard(*flip_ioc_));
  flip_descriptor_.emplace(*flip_ioc_);
  // assign() makes asio own the fd; StopFlipReader releases it before reset so
  // drm_dev_ (the fd owner) is not double-closed.
  flip_descriptor_->assign(drm_dev_->fd());
  ArmFlipRead();
  flip_thread_ = std::thread([this]() { flip_ioc_->run(); });
  flip_reader_running_ = true;
  ihs::log::info("[DrmDisplay] flip reader started on fd={}", drm_dev_->fd());
}

void DrmDisplay::ArmFlipRead() {
  if (!flip_descriptor_.has_value()) {
    return;
  }
  flip_descriptor_->async_wait(
      asio::posix::stream_descriptor::wait_read,
      [this](const std::error_code& ec) {
        if (ec) {
          // operation_aborted fires on cancel() at teardown -- quiet path.
          if (ec != asio::error::operation_aborted) {
            ihs::log::warn("[DrmDisplay] flip reader wait: {}", ec.message());
          }
          return;
        }
        DrainFlip();
        ArmFlipRead();  // re-arm for the next vblank
      });
}

void DrmDisplay::DrainFlip() {
  // The reader thread's re-arm callback: drain whatever is ready right now.
  // Never polls the waker -- consuming it here would leave a raster thread
  // parked with nothing left to wake it.
  (void)DrainImpl(0, /*use_waker=*/false);
}

void DrmDisplay::WakeFlipDrain() const {
  flip_waker_.Wake();
}

bool DrmDisplay::DrainReadyFlips(const int timeout_ms) {
  return DrainImpl(timeout_ms, /*use_waker=*/true);
}

bool DrmDisplay::DrainImpl(const int timeout_ms, const bool use_waker) {
  if (!drm_dev_.has_value() || flip_handler_ == nullptr) {
    return false;
  }
  const int fd = drm_dev_->fd();
  // Wait for readability WITHOUT the lock so the reader thread and the raster
  // thread can both block here; whichever wins the drain locks below.
  //
  // The waker rides in this poll set for the raster path (#367). Without it,
  // a thread that observed the flip pending and then entered the poll after
  // the reader had already consumed the event would wait out the whole budget:
  // the event is gone, so the fd never becomes readable again. A negative fd
  // (WakeEventFd's degraded mode) is ignored by poll, which is the old
  // behavior.
  pollfd pfds[2];
  pfds[0] = pollfd{fd, POLLIN, 0};
  pfds[1] = pollfd{use_waker ? flip_waker_.fd() : -1, POLLIN, 0};
  if (::poll(pfds, 2, timeout_ms) <= 0) {
    return false;
  }
  if ((pfds[1].revents & POLLIN) != 0) {
    // Woken because the flag was cleared elsewhere. Clear the eventfd and let
    // the caller re-check it; there is no event of ours left to drain.
    flip_waker_.Drain();
    return false;
  }
  const pollfd& pfd = pfds[0];
  if ((pfd.revents & POLLIN) == 0) {
    return false;
  }
  // Serialize the actual fd read: two threads may have seen it readable, but
  // only one may consume the event. The loser re-polls(0) below, finds nothing,
  // and returns -- no double-read, no lost event. The handler (user_data == the
  // committing sink) records the flip, clears its flip_pending_, and returns
  // the vsync baton; safe from either thread (flip_pending_ is atomic and
  // DeliverVsync marshals onto the runner strand).
  const std::lock_guard<std::mutex> lock(flip_drain_mu_);
  pollfd pfd2{fd, POLLIN, 0};
  if (::poll(&pfd2, 1, 0) <= 0 || (pfd2.revents & POLLIN) == 0) {
    return false;
  }
  drmEventContext ctx{};
  ctx.version = 2;
  ctx.page_flip_handler = flip_handler_;
  drmHandleEvent(fd, &ctx);
  return true;
}

void DrmDisplay::StopFlipReader() {
  if (!flip_reader_running_) {
    return;
  }
  // The reader first: it re-arms the descriptor from its own thread, and a
  // descriptor is not to be used from two at once. stop() wakes it out of
  // epoll_wait.
  flip_work_.reset();  // drop the work guard so run() can return
  if (flip_ioc_) {
    flip_ioc_->stop();
  }
  if (flip_thread_.joinable()) {
    flip_thread_.join();
  }
  if (flip_descriptor_.has_value()) {
    std::error_code ec;
    flip_descriptor_->cancel(ec);
    (void)flip_descriptor_->release();  // detach the fd; drm_dev_ closes it
    flip_descriptor_.reset();
  }
  flip_ioc_.reset();
  flip_reader_running_ = false;
}

void DrmDisplay::ReservePlanes(const std::vector<uint32_t>& planes) {
  const std::lock_guard<std::mutex> lock(reserved_planes_mu_);
  for (const uint32_t id : planes) {
    if (std::find(reserved_planes_.begin(), reserved_planes_.end(), id) ==
        reserved_planes_.end()) {
      reserved_planes_.push_back(id);
    }
  }
}

std::vector<uint32_t> DrmDisplay::ReservedPlanes() const {
  const std::lock_guard<std::mutex> lock(reserved_planes_mu_);
  return reserved_planes_;
}

void DrmDisplay::SetEventLoop(asio::io_context& ioc) {
  // Same gate the session's monitor honors.
  const char* gate = std::getenv("IVI_DRM_HOTPLUG");
  if (gate != nullptr && std::string_view(gate) == "0") {
    ihs::log::debug(
        "[DrmDisplay] connector hotplug disabled (IVI_DRM_HOTPLUG=0)");
    return;
  }

  auto hp = drm::display::HotplugMonitor::open();
  if (!hp) {
    // Non-fatal: everything else works, just without connector notifications.
    ihs::log::warn("[DrmDisplay] hotplug monitor unavailable: {}",
                   hp.error().message());
    return;
  }
  hotplug_.emplace(std::move(*hp));
  hotplug_->set_handler([this](const drm::display::HotplugEvent& e) {
    // Only note that something happened. dispatch() calls this once per
    // accepted uevent, and a plug event routinely produces several; rescanning
    // here would re-enumerate the card once per event and report the same
    // change repeatedly. The rescan happens once, after the drain.
    //
    // The CONNECTOR hint is deliberately ignored: it is absent on older
    // kernels and on blanket events (GPU reset), and a full rescan is correct
    // in every case -- including the one the hint would get wrong.
    (void)e;
    hotplug_pending_ = true;
  });

  hotplug_fd_.emplace(ioc, hotplug_->fd());
  app_ioc_.store(&ioc, std::memory_order_release);
  ArmHotplugWait();
  output_provider_.SetHotplugAvailable(true);
  ihs::log::debug("[DrmDisplay] connector hotplug wired to the App reactor");
}

void DrmDisplay::WatchOtherCard(const std::string& device_path) {
  if (homescreen::DrmSession::SameDevice(device_path, device_path_)) {
    return;
  }
  for (const auto& card : other_cards_) {
    if (homescreen::DrmSession::SameDevice(device_path, card->path)) {
      return;
    }
  }
  auto card = std::make_unique<OtherCard>(this, device_path);
  // Seeds the baseline, so the first rescan reports changes from here on.
  card->provider.SetOutputListener(card.get());
  ihs::log::debug("[DrmDisplay] watching connectors on {} too", device_path);
  other_cards_.push_back(std::move(card));
}

void DrmDisplay::SetOtherCardListener(OtherCardFn fn) {
  other_card_fn_ = std::move(fn);
}

void DrmDisplay::SetOtherCardRescanListener(OtherCardRescanFn fn) {
  other_card_rescan_fn_ = std::move(fn);
}

void DrmDisplay::RescanOtherCards() {
  for (const auto& card : other_cards_) {
    card->provider.RescanAndNotify();
    if (other_card_rescan_fn_) {
      other_card_rescan_fn_(card->path, card->provider.LastOutputs());
    }
  }
}

void DrmDisplay::ArmHotplugWait() {
  if (!hotplug_fd_.has_value()) {
    return;
  }
  hotplug_fd_->async_wait(
      asio::posix::stream_descriptor::wait_read,
      [this](const std::error_code& ec) {
        if (ec) {
          return;  // canceled at teardown
        }
        // dispatch() drains every pending uevent and calls the handler for
        // each that passes its DRM + HOTPLUG filter; the handler only sets the
        // flag, so a burst of events becomes one rescan here.
        hotplug_pending_ = false;
        if (hotplug_ && !hotplug_->dispatch()) {
          ihs::log::warn("[DrmDisplay] hotplug dispatch failed");
        }
        if (hotplug_pending_) {
          output_provider_.RescanAndNotify();
          RescanOtherCards();
        }
        ArmHotplugWait();
      });
}

void DrmDisplay::StartEvents() {
  if (!input_enabled_) {
    // Seat left unstarted on purpose (SetInputEnabled(false)) — libinput never
    // opens /dev/input/event*. The leased factory does this when a host Wayland
    // session is present; the reason was logged there.
    return;
  }
  if (seat_) {
    seat_->Start();
  }
}

void DrmDisplay::StopEvents() {
  if (seat_) {
    seat_->Stop();
  }
}

void DrmDisplay::SetViewControllerState(
    FlutterDesktopViewControllerState* state) {
  view_controller_state_ = state;
  if (seat_) {
    seat_->SetViewControllerState(state);
  }
}

void DrmDisplay::SetViewportSize(const int32_t width, const int32_t height) {
  width_ = width;
  height_ = height;
  if (auto* drm_seat = dynamic_cast<homescreen::DrmSeat*>(seat_.get())) {
    drm_seat->SetViewport(width, height);
  }
}

void DrmDisplay::SetCursor(homescreen::DrmCursor* cursor) {
  // The seat's polymorphic base ISeat has no cursor hook — that's
  // intentional, only the DRM seat drives a KMS cursor. Cast to the
  // concrete type and forward; the cast fails only if the build mixes
  // a non-DRM seat with this display, which doesn't happen today.
  if (auto* drm_seat = dynamic_cast<homescreen::DrmSeat*>(seat_.get())) {
    drm_seat->SetCursor(cursor);
  }
}

void DrmDisplay::SetGlCursor(homescreen::ICursorPositionSink* sink) {
  if (auto* drm_seat = dynamic_cast<homescreen::DrmSeat*>(seat_.get())) {
    drm_seat->SetGlCursor(sink);
  }
}

void DrmDisplay::SetCursorRotation(const int32_t degrees) {
  if (auto* drm_seat = dynamic_cast<homescreen::DrmSeat*>(seat_.get())) {
    drm_seat->SetCursorRotation(degrees);
  }
}

void DrmDisplay::SetCursorShapeSink(homescreen::ICursorShapeSink* sink) {
  shape_sink_ = sink;
  // They belong to the view whose sink this replaces.
  extra_shape_sinks_.clear();
}

void DrmDisplay::AddViewInput(homescreen::ViewInput input) {
  if (input.shape_sink != nullptr) {
    extra_shape_sinks_.push_back(input.shape_sink);
  }
  if (auto* drm_seat = dynamic_cast<homescreen::DrmSeat*>(seat_.get())) {
    drm_seat->AddViewInput(std::move(input));
  }
}

void DrmDisplay::OnViewOutputChanged(
    const FlutterDesktopViewControllerState* state,
    const int64_t view_id,
    const std::optional<std::pair<int32_t, int32_t>> extent) {
  if (seat_) {
    seat_->OnViewOutputChanged(state, view_id, extent);
  }
}

bool DrmDisplay::ActivateSystemCursor(const int32_t /*device*/,
                                      const std::string& kind) const {
  const char* const name = homescreen::CursorKindToXcursorName(kind);
  for (auto* sink : extra_shape_sinks_) {
    (void)sink->SetShape(name);
  }
  return shape_sink_ == nullptr || shape_sink_->SetShape(name);
}

bool DrmDisplay::SetCustomCursor(const int32_t /*device*/,
                                 const std::vector<uint8_t>& pixels,
                                 const int32_t width,
                                 const int32_t height,
                                 const int32_t hotspot_x,
                                 const int32_t hotspot_y) {
  if (shape_sink_ == nullptr && extra_shape_sinks_.empty()) {
    return false;
  }
  if (width <= 0 || height <= 0) {
    return false;
  }
  // Checked rather than trusted: these bytes cross a channel from another
  // language, and the sink reads width * height whole pixels out of them.
  const auto needed =
      static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
  if (pixels.size() != needed) {
    ihs::log::warn("[DrmDisplay] custom cursor: got {} bytes, {}x{} needs {}",
                   pixels.size(), width, height, needed);
    return false;
  }
  // The channel carries bytes; the sinks take whole premultiplied pixels.
  // Copied rather than reinterpreted in place because the vector's data has
  // only byte alignment.
  std::vector<uint32_t> argb(static_cast<size_t>(width) *
                             static_cast<size_t>(height));
  std::memcpy(argb.data(), pixels.data(), needed);
  bool ok = true;
  const auto set = [&](homescreen::ICursorShapeSink* sink) {
    ok = sink->SetImage(argb.data(), static_cast<uint32_t>(width),
                        static_cast<uint32_t>(height), hotspot_x, hotspot_y) &&
         ok;
  };
  if (shape_sink_ != nullptr) {
    set(shape_sink_);
  }
  for (auto* sink : extra_shape_sinks_) {
    set(sink);
  }
  return ok;
}

bool DrmDisplay::ClearCustomCursor(const int32_t device) {
  // Back to the themed shape, which is where the cursor would have been had
  // nothing set a custom one.
  return ActivateSystemCursor(device, "basic");
}

void DrmDisplay::SetInputTransforms(const std::vector<std::string>& specs) {
  if (auto* drm_seat = dynamic_cast<homescreen::DrmSeat*>(seat_.get())) {
    drm_seat->SetInputTransforms(specs);
  }
}

void DrmDisplay::SetRegionLayout(const int32_t x, const int32_t y) {
  if (auto* drm_seat = dynamic_cast<homescreen::DrmSeat*>(seat_.get())) {
    drm_seat->SetRegionLayout(x, y);
  }
}

void DrmDisplay::SetRegionTouchDevice(const std::string& name) {
  if (auto* drm_seat = dynamic_cast<homescreen::DrmSeat*>(seat_.get())) {
    drm_seat->SetRegionTouchDevice(name);
  }
}
