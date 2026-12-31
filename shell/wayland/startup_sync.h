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

#include <poll.h>
#include <wayland-client.h>
#include <cerrno>
#include <chrono>

namespace ivi {

// Startup owns dispatch on the default queue. Use a single deadline even
// when unrelated events arrive or the socket needs several writable waits.
inline bool WaitForWayland(
    wl_display* display,
    const bool& done,
    std::chrono::milliseconds budget = std::chrono::seconds(5)) {
  using Clock = std::chrono::steady_clock;
  const auto deadline = Clock::now() + budget;
  while (Clock::now() < deadline) {
    if (done) {
      return true;
    }
    if (wl_display_prepare_read(display) != 0) {
      if (wl_display_dispatch_pending(display) < 0) {
        return false;
      }
      continue;
    }
    pollfd fd{wl_display_get_fd(display), POLLIN, 0};
    if (wl_display_flush(display) < 0) {
      if (errno == EAGAIN) {
        fd.events |= POLLOUT;
      } else if (errno != EPIPE) {  // after EPIPE, read the reason
        wl_display_cancel_read(display);
        return false;
      }
    }
    const auto left =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
    if (left.count() <= 0) {
      wl_display_cancel_read(display);
      break;
    }
    const int ready = poll(&fd, 1, static_cast<int>(left.count()));
    if (ready > 0 && (fd.revents & POLLIN)) {
      if (wl_display_read_events(display) < 0) {
        return false;
      }
    } else {
      const bool retry = (ready < 0 && errno == EINTR) ||
                         (ready > 0 && (fd.revents & POLLOUT) &&
                          !(fd.revents & (POLLERR | POLLHUP | POLLNVAL)));
      wl_display_cancel_read(display);
      if (!retry) {
        return false;
      }
    }
  }
  return false;
}

inline bool StartupRoundtrip(
    wl_display* display,
    std::chrono::milliseconds budget = std::chrono::seconds(5)) {
  bool done = false;
  static constexpr wl_callback_listener listener{
      [](void* data, wl_callback*, uint32_t) {
        *static_cast<bool*>(data) = true;
      }};
  auto* callback = wl_display_sync(display);
  if (!callback) {
    return false;
  }
  const bool ok = wl_callback_add_listener(callback, &listener, &done) == 0 &&
                  WaitForWayland(display, done, budget);
  wl_callback_destroy(callback);
  return ok;
}

}  // namespace ivi
