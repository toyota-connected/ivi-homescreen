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

#include "backend/drm_kms_egl/drm_other_card.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <system_error>
#include <utility>

#include <xf86drm.h>

#include "backend/drm_kms_egl/driver_probe.h"
#include "backend/drm_kms_egl/drm_session.h"
#include "logging/logging.h"

std::unique_ptr<DrmOtherCard> DrmOtherCard::Open(
    const std::string& path,
    homescreen::DrmSession* session,
    std::string& err) {
  auto card = std::unique_ptr<DrmOtherCard>(new DrmOtherCard());
  card->path_ = path;
  card->session_ = session;
  if (!card->Reopen(err)) {
    return nullptr;
  }
  return card;
}

bool DrmOtherCard::Reopen(std::string& err) {
  if (is_open()) {
    return true;
  }
  if (session_ != nullptr) {
    // The seat's: libseat hands master over with the session and keeps the
    // fd across a pause, so the card resumes with the primary one.
    const int fd = session_->TakeDevice(path_);
    if (fd < 0) {
      err = "the session would not give " + path_;
      return false;
    }
    device_.emplace(drm::Device::from_fd(fd));
  } else {
    auto dev = drm::Device::open(path_);
    if (!dev) {
      err = "drm::Device::open(" + path_ + "): " + dev.error().message();
      return false;
    }
    if (drmSetMaster(dev->fd()) != 0) {
      err = "cannot be DRM master on " + path_ + ": " + std::strerror(errno);
      return false;
    }
    device_.emplace(std::move(dev.value()));
    own_master_ = true;
  }
  (void)device_->enable_universal_planes();
  (void)device_->enable_atomic();
  open_.store(true, std::memory_order_release);
  return true;
}

void DrmOtherCard::Close() {
  if (!is_open()) {
    return;
  }
  StopFlipReader();
  open_.store(false, std::memory_order_release);
  const int fd = device_->fd();
  if (own_master_) {
    (void)drmDropMaster(fd);
    own_master_ = false;
  }
  device_.reset();
  if (session_ != nullptr) {
    session_->ReleaseDevice(path_, fd);  // device_ only borrowed it
  }
  used_crtcs_.clear();
  const std::lock_guard<std::mutex> lock(reserved_mu_);
  reserved_.clear();
}

DrmOtherCard::~DrmOtherCard() {
  StopFlipReader();
  if (own_master_ && device_.has_value()) {
    (void)drmDropMaster(device_->fd());
  }
}

void DrmOtherCard::SetResolved(
    std::unique_ptr<homescreen::driver_probe::Resolved> r) {
  resolved_ = std::move(r);
}

void DrmOtherCard::StartFlipReader(const FlipHandler handler) {
  if (flip_ioc_ != nullptr || handler == nullptr) {
    return;
  }
  flip_handler_ = handler;
  flip_ioc_ = std::make_unique<asio::io_context>(ASIO_CONCURRENCY_HINT_1);
  flip_work_.emplace(asio::make_work_guard(*flip_ioc_));
  flip_descriptor_.emplace(*flip_ioc_);
  // asio owns the fd while assigned; StopFlipReader releases it first, so the
  // device is the one that closes it.
  flip_descriptor_->assign(device_->fd());
  ArmFlipRead();
  flip_thread_ = std::thread([this]() { flip_ioc_->run(); });
  ihs::log::info("[DrmOtherCard] flip reader started on {} (fd={})", path_,
                 device_->fd());
}

void DrmOtherCard::ArmFlipRead() {
  flip_descriptor_->async_wait(
      asio::posix::stream_descriptor::wait_read,
      [this](const std::error_code& ec) {
        if (ec) {
          if (ec != asio::error::operation_aborted) {
            ihs::log::warn("[DrmOtherCard] flip reader wait on {}: {}", path_,
                           ec.message());
          }
          return;
        }
        // The only reader of this fd: the compositors here wait on their own
        // flag, which the handler clears.
        drmEventContext ctx{};
        ctx.version = 2;
        ctx.page_flip_handler = flip_handler_;
        drmHandleEvent(device_->fd(), &ctx);
        ArmFlipRead();
      });
}

void DrmOtherCard::StopFlipReader() {
  if (flip_ioc_ == nullptr) {
    return;
  }
  // The reader first: it re-arms the descriptor from its own thread, and a
  // descriptor is not to be used from two at once. stop() wakes it.
  flip_work_.reset();
  flip_ioc_->stop();
  if (flip_thread_.joinable()) {
    flip_thread_.join();
  }
  if (flip_descriptor_.has_value()) {
    std::error_code ec;
    flip_descriptor_->cancel(ec);
    (void)flip_descriptor_->release();
    flip_descriptor_.reset();
  }
  flip_ioc_.reset();
}

void DrmOtherCard::ReservePlanes(const std::vector<uint32_t>& planes) {
  const std::lock_guard<std::mutex> lock(reserved_mu_);
  for (const uint32_t id : planes) {
    if (std::find(reserved_.begin(), reserved_.end(), id) == reserved_.end()) {
      reserved_.push_back(id);
    }
  }
}

std::vector<uint32_t> DrmOtherCard::ReservedPlanes() const {
  const std::lock_guard<std::mutex> lock(reserved_mu_);
  return reserved_;
}
