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

#include <wayland-client.h>
#include <asio/posix/stream_descriptor.hpp>
#include <cerrno>
#include <functional>
#include <memory>
#include <utility>

// Single reactor thread. Stop synchronously before disconnecting the display.
// Queued completions hold only weak references across teardown.
class WaylandDisplayIo : public std::enable_shared_from_this<WaylandDisplayIo> {
 public:
  WaylandDisplayIo(asio::io_context& loop,
                   wl_display* display,
                   std::function<void()> dispatched,
                   std::function<void(int)> failed)
      : display_(display),
        fd_(loop, wl_display_get_fd(display)),
        dispatched_(std::move(dispatched)),
        failed_(std::move(failed)) {}

  ~WaylandDisplayIo() { Stop(); }

  void Stop() {
    if (fd_.is_open()) {
      CancelRead();
      fd_.release();  // libwayland owns the socket
    }
  }

  void Arm() {
    if (!Prepare()) {
      return;
    }
    fd_.async_wait(Descriptor::wait_read, [weak = weak_from_this()](auto ec) {
      if (auto self = weak.lock(); self && self->fd_.is_open()) {
        self->Read(ec);
      }
    });
  }

  void WithoutPendingRead(const std::function<void()>& fn) {
    const bool restore = prepared_;
    CancelRead();
    fn();
    if (restore) {
      Prepare();  // The original Asio read wait is still active.
    }
  }

 private:
  using Descriptor = asio::posix::stream_descriptor;

  void CancelRead() {
    if (std::exchange(prepared_, false)) {
      wl_display_cancel_read(display_);
    }
  }

  void Fail(int error) {
    Stop();
    failed_(error);
  }

  bool Prepare() {
    if (!fd_.is_open()) {
      return false;
    }
    while (wl_display_prepare_read(display_) != 0) {
      if (wl_display_dispatch_pending(display_) < 0) {
        Fail(errno);
        return false;
      }
    }
    prepared_ = true;
    Flush();
    return fd_.is_open();
  }

  void Flush() {
    if (wl_display_flush(display_) >= 0) {
      return;
    }
    if (errno == EPIPE) {
      return;  // The read still pending gets the protocol error, or the EOF.
    }
    if (errno != EAGAIN) {
      Fail(errno);
      return;
    }
    if (std::exchange(writing_, true)) {
      return;
    }
    fd_.async_wait(Descriptor::wait_write, [weak = weak_from_this()](auto ec) {
      if (auto self = weak.lock(); self && self->fd_.is_open()) {
        self->writing_ = false;
        if (ec) {
          self->Fail(ec.value());
        } else {
          self->Flush();
        }
      }
    });
  }

  void Read(const std::error_code& ec) {
    if (ec) {
      Fail(ec.value());
      return;
    }
    prepared_ = false;  // read_events consumes the prepare even on error.
    if (wl_display_read_events(display_) < 0 ||
        wl_display_dispatch_pending(display_) < 0) {
      Fail(errno);
      return;
    }
    dispatched_();
    Arm();
  }

  wl_display* display_;
  Descriptor fd_;
  std::function<void()> dispatched_;
  std::function<void(int)> failed_;
  bool prepared_{false};
  bool writing_{false};
};
