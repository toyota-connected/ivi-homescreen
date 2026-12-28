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

#include "backend/drm_kms_egl/drm_session.h"
#include "logging/logging.h"

#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

#include "logging.h"
#include "shutdown_flag.h"

namespace homescreen {

namespace {
// Short enough that a Stop() during VT activity feels responsive; long
// enough that the thread doesn't wake needlessly on an idle system.
constexpr int kPollTimeoutMs = 200;
}  // namespace

std::unique_ptr<DrmSession> DrmSession::Open() {
  auto seat_opt = drm::session::Seat::open();
  if (!seat_opt) {
    return nullptr;
  }
  // make_unique can't see the private ctor; use new directly.
  return std::unique_ptr<DrmSession>(new DrmSession(std::move(*seat_opt)));
}

DrmSession::DrmSession(drm::session::Seat seat) : seat_(std::move(seat)) {
  // Set callbacks before starting the dispatch thread so they're live
  // for any event the first dispatch() call drains.
  //
  // Default pause behavior (no lifecycle handler installed yet): raise
  // SIGTERM so a partially-initialized process exits cleanly rather
  // than wedging the seat. Once DrmBackend calls SetLifecycleHandlers,
  // the installed handler takes over and the process stays alive
  // across VT switches.
  seat_.set_pause_callback([this]() {
    std::vector<PauseFn> handlers;
    {
      std::lock_guard lk(lifecycle_mu_);
      for (const auto& [id, h] : pause_handlers_) {
        handlers.push_back(h);
      }
    }
    if (!handlers.empty()) {
      const std::lock_guard running(dispatch_mu_);
      for (auto& h : handlers) {
        h();
      }
      return;
    }
    ihs::log::warn(
        "[DrmSession] session preempted (VT switch-out) before lifecycle "
        "handlers installed — raising SIGTERM");
    raise(SIGTERM);
  });
  seat_.set_resume_callback([this](std::string_view path, int new_fd) {
    std::vector<ResumeFn> handlers;
    {
      std::lock_guard lk(lifecycle_mu_);
      for (const auto& [id, h] : resume_handlers_) {
        handlers.push_back(h);
      }
    }
    if (!handlers.empty()) {
      const std::lock_guard running(dispatch_mu_);
      for (auto& h : handlers) {
        h(path, new_fd);
      }
      return;
    }
    ihs::log::warn(
        "[DrmSession] resume for {} (fd={}) ignored — no lifecycle handler",
        std::string(path), new_fd);
  });
  const char* hotplug_gate = std::getenv("IVI_DRM_HOTPLUG");
  if (hotplug_gate == nullptr || std::string_view(hotplug_gate) != "0") {
    if (auto hp = drm::display::HotplugMonitor::open()) {
      hotplug_.emplace(std::move(*hp));
      hotplug_->set_handler([this](const drm::display::HotplugEvent& e) {
        std::vector<HotplugHandler> local;
        {
          std::lock_guard lk(hotplug_handler_mu_);
          for (const auto& [id, h] : hotplug_handlers_) {
            local.push_back(h);
          }
        }
        const std::lock_guard running(dispatch_mu_);
        for (auto& h : local) {
          h(e);
        }
      });
    } else {
      ihs::log::warn("[DrmSession] hotplug monitor unavailable: {}",
                     hp.error().message());
    }
  }

  thread_ = std::thread(&DrmSession::DispatchLoop, this);
}

DrmSession::~DrmSession() {
  stop_.store(true, std::memory_order_release);
  // Store the flag, then wake. That order closes the lost-wake window: the
  // eventfd stays readable across the dispatcher's check/block boundary, so a
  // Wake() landing between its stop_ check and its poll() is still seen.
  waker_.Wake();
  if (thread_.joinable()) {
    thread_.join();
  }
  // drm::session::Seat destructor closes every tracked device fd and
  // releases the seat itself.
}

int DrmSession::TakeDevice(const std::string& path) {
  // preserve_fd_across_resume = true: logind/seatd revoke the master
  // capability without invalidating the fd integer. Keeping the same
  // fd lets DrmBackend keep its GBM / EGL / property-blob / FB-ID
  // state alive across VT switches and just re-modeset on resume.
  drm::session::TakeDeviceOpts opts{};
  opts.preserve_fd_across_resume = true;
  auto handle = seat_.take_device(path, opts);
  if (!handle) {
    return -1;
  }
  return handle->fd;
}

void DrmSession::ReleaseDevice(const std::string& path, const int fd) {
  seat_.release_device(path);
  if (fd >= 0) {
    ::close(fd);
  }
}

drm::input::InputDeviceOpener DrmSession::InputOpener() {
  return seat_.input_opener();
}

int DrmSession::SwitchSession(const int session_num) {
  auto r = seat_.switch_session(session_num);
  if (!r) {
    return r.error().value();
  }
  return 0;
}

DrmSession::HandlerId DrmSession::AddPauseHandler(PauseFn on_pause) {
  const HandlerId id = next_handler_id_.fetch_add(1);
  std::lock_guard lk(lifecycle_mu_);
  pause_handlers_.emplace_back(id, std::move(on_pause));
  return id;
}

DrmSession::HandlerId DrmSession::AddResumeHandler(ResumeFn on_resume) {
  const HandlerId id = next_handler_id_.fetch_add(1);
  std::lock_guard lk(lifecycle_mu_);
  resume_handlers_.emplace_back(id, std::move(on_resume));
  return id;
}

void DrmSession::RemoveHandler(const HandlerId id) {
  const auto drop = [id](auto& list) {
    list.erase(std::remove_if(list.begin(), list.end(),
                              [id](const auto& e) { return e.first == id; }),
               list.end());
  };
  {
    std::lock_guard lk(lifecycle_mu_);
    drop(pause_handlers_);
    drop(resume_handlers_);
  }
  {
    std::lock_guard lk(hotplug_handler_mu_);
    drop(hotplug_handlers_);
  }
  // A handler snapshotted before the erase may still be running; wait it out,
  // unless this is that handler, which holds the lock already.
  if (std::this_thread::get_id() != thread_.get_id()) {
    const std::lock_guard running(dispatch_mu_);
  }
}

bool DrmSession::SameDevice(const std::string_view a,
                            const std::string_view b) {
  if (a == b) {
    return true;
  }
  struct stat sa{};
  struct stat sb{};
  return ::stat(std::string(a).c_str(), &sa) == 0 &&
         ::stat(std::string(b).c_str(), &sb) == 0 && S_ISCHR(sa.st_mode) &&
         S_ISCHR(sb.st_mode) && sa.st_rdev == sb.st_rdev;
}

std::shared_ptr<DrmSession> DrmSession::Shared() {
  static std::mutex mu;
  static std::weak_ptr<DrmSession> shared;
  const std::lock_guard lock(mu);
  if (auto live = shared.lock()) {
    return live;
  }
  std::shared_ptr<DrmSession> fresh = Open();
  shared = fresh;
  return fresh;
}

void DrmSession::DispatchLoop() {
  const int seat_fd = seat_.poll_fd();
  if (seat_fd < 0) {
    // No backend-backed poll fd — shouldn't happen because Open() would
    // have returned nullptr, but fail soft rather than busy-looping.
    ihs::log::warn("[DrmSession] poll_fd() returned -1; dispatcher exiting");
    return;
  }
  int hp_fd = hotplug_ ? hotplug_->fd() : -1;
  const int wake_fd = waker_.fd();
  constexpr short kErr = POLLERR | POLLHUP | POLLNVAL;

  // Block indefinitely. Both the seat and the hotplug fd are readable exactly
  // when there is something to dispatch, so a timeout would only serve to
  // re-check stop_ -- and stop_ changes once, at teardown, where the
  // destructor wakes us instead. Degraded mode (eventfd() unavailable, fd()
  // is -1) keeps the old cap so teardown is still observed promptly.
  const int timeout_ms = wake_fd >= 0 ? -1 : kPollTimeoutMs;

  while (!stop_.load(std::memory_order_acquire)) {
    // Indices rather than fixed slots: hotplug can be dropped mid-loop on a
    // bad fd, and the waker is absent in degraded mode, so the set is rebuilt
    // each iteration and the slots move.
    pollfd pfds[3];
    nfds_t nfds = 0;
    const int seat_idx = static_cast<int>(nfds);
    pfds[nfds++] = {seat_fd, POLLIN, 0};
    const int hp_idx = hp_fd >= 0 ? static_cast<int>(nfds) : -1;
    if (hp_fd >= 0) {
      pfds[nfds++] = {hp_fd, POLLIN, 0};
    }
    const int wake_idx = wake_fd >= 0 ? static_cast<int>(nfds) : -1;
    if (wake_fd >= 0) {
      pfds[nfds++] = {wake_fd, POLLIN, 0};
    }
    const int r = poll(pfds, nfds, timeout_ms);
    if (r < 0) {
      if (errno == EINTR) {
        continue;
      }
      ihs::log::error("[DrmSession] poll: {}", std::strerror(errno));
      break;
    }
    if (r > 0) {
      // Drain first: the only writer is the destructor, so a readable waker
      // means stop_ is already set and the loop condition will end us. Drain
      // regardless so a spurious wake cannot spin the loop.
      if (wake_idx >= 0 && (pfds[wake_idx].revents & POLLIN) != 0) {
        waker_.Drain();
      }
      if ((pfds[seat_idx].revents & kErr) != 0) {
        // The seat backend went away (seatd exited; with libseat's builtin
        // backend that is our own forked child). No more pause/resume, so
        // shut the shell down rather than run on without a session. Not at
        // teardown, where the seat closing under us is expected.
        //
        // Clear the run flag directly rather than raise(SIGTERM): the session
        // opens while App is being constructed, before main() installs the
        // shutdown handlers, and SIGTERM's default action there would end the
        // process without restoring the CRTC or the VT. Run() sees the flag
        // whenever it gets to it.
        if (stop_.load(std::memory_order_acquire)) {
          break;
        }
        ihs::log::error(
            "[DrmSession] seat fd error (revents={:#x}); shutting down",
            static_cast<unsigned>(pfds[seat_idx].revents));
        RequestShutdown();
        break;
      }
      if ((pfds[seat_idx].revents & POLLIN) != 0) {
        seat_.dispatch();
      }
      if (hp_idx >= 0) {
        if ((pfds[hp_idx].revents & kErr) != 0) {
          // Drop the hotplug monitor and keep serving the seat. A bad
          // hotplug fd shouldn't silently busy-loop the seat dispatcher.
          ihs::log::warn(
              "[DrmSession] hotplug fd error (revents={:#x}); disabling "
              "monitor",
              static_cast<unsigned>(pfds[hp_idx].revents));
          hotplug_.reset();
          hp_fd = -1;
        } else if ((pfds[hp_idx].revents & POLLIN) != 0) {
          if (auto rc = hotplug_->dispatch(); !rc) {
            ihs::log::warn("[DrmSession] hotplug dispatch: {}",
                           rc.error().message());
          }
        }
      }
    }
  }
}

DrmSession::HandlerId DrmSession::AddHotplugHandler(HotplugHandler handler) {
  const HandlerId id = next_handler_id_.fetch_add(1);
  std::lock_guard lk(hotplug_handler_mu_);
  hotplug_handlers_.emplace_back(id, std::move(handler));
  return id;
}

}  // namespace homescreen
