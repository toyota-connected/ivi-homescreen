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

namespace homescreen {
class DrmSession;
}
namespace homescreen::driver_probe {
struct Resolved;
}

// A card other than the one drm-kms-egl renders on, driving additional outputs
// of the same engine (#1004). What the primary card gets from DrmDisplay, this
// gives an output on another card: the card's fd, the planes its outputs have
// taken, the CRTCs they drive, the driver probe, and a reader for its flip
// events. Rendering stays on the primary card's GPU; the compositor of an
// output here allocates its buffers LINEAR and imports them on this card.
class DrmOtherCard {
 public:
  using FlipHandler = void (*)(int fd,
                               unsigned int sequence,
                               unsigned int tv_sec,
                               unsigned int tv_usec,
                               void* user_data);

  // Opens @p path through @p session when there is one, so it pauses and
  // resumes with the seat; else directly, taking master. Null with @p err set
  // when the card cannot be had.
  static std::unique_ptr<DrmOtherCard> Open(const std::string& path,
                                            homescreen::DrmSession* session,
                                            std::string& err);
  ~DrmOtherCard();

  // Give the card up while no output on it is connected (#1035), and take it
  // again when one is back. Closed, fd() is -1 and device() must not be used;
  // the driver probe stays. Platform thread, and not with a lock held that a
  // session handler takes.
  void Close();
  [[nodiscard]] bool Reopen(std::string& err);
  [[nodiscard]] bool is_open() const {
    return open_.load(std::memory_order_acquire);
  }

  DrmOtherCard(const DrmOtherCard&) = delete;
  DrmOtherCard& operator=(const DrmOtherCard&) = delete;

  [[nodiscard]] const std::string& path() const { return path_; }
  [[nodiscard]] const drm::Device& device() const { return *device_; }
  [[nodiscard]] drm::Device& device() { return *device_; }
  [[nodiscard]] int fd() const { return is_open() ? device_->fd() : -1; }

  // Starts the card's flip reader, dispatching each event to @p handler with
  // the committing compositor as user_data. Idempotent.
  void StartFlipReader(FlipHandler handler);
  // Joins the reader. Before the compositors here go: an event it is
  // dispatching names one of them.
  void StopFlipReader();

  // As DrmDisplay's: planes an output here holds, excluded by the next.
  void ReservePlanes(const std::vector<uint32_t>& planes);
  [[nodiscard]] std::vector<uint32_t> ReservedPlanes() const;

  // CRTCs the outputs on this card drive. Platform thread.
  std::vector<uint32_t>& used_crtcs() { return used_crtcs_; }

  // The driver probe, made for the first output on the card and shared by the
  // rest, as the primary card's is.
  [[nodiscard]] const homescreen::driver_probe::Resolved* resolved() const {
    return resolved_.get();
  }
  void SetResolved(std::unique_ptr<homescreen::driver_probe::Resolved> r);

 private:
  DrmOtherCard() = default;
  void ArmFlipRead();

  std::string path_;
  std::optional<drm::Device> device_;
  std::atomic<bool> open_{false};
  homescreen::DrmSession* session_ = nullptr;
  bool own_master_ = false;
  std::unique_ptr<homescreen::driver_probe::Resolved> resolved_;
  std::vector<uint32_t> used_crtcs_;

  mutable std::mutex reserved_mu_;
  std::vector<uint32_t> reserved_;

  FlipHandler flip_handler_ = nullptr;
  std::unique_ptr<asio::io_context> flip_ioc_;
  std::optional<asio::executor_work_guard<asio::io_context::executor_type>>
      flip_work_;
  std::optional<asio::posix::stream_descriptor> flip_descriptor_;
  std::thread flip_thread_;
};
