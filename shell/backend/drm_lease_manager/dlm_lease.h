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
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// A lease from the AGL DRM lease manager (#1002), for the drm-lease-manager
// backends: https://git.automotivelinux.org/src/drm-lease-manager/
//
// The manager runs where the card is (a container host, say), holds DRM
// master, and hands a lease to whoever connects to its socket for it: one or
// more connectors with their CRTCs and planes, as its config lists them. A
// lease is named <device>-<connector> ("card0-HDMI-A-1"), and its socket is
// $DLM_RUNTIME_PATH/<name>, or libdlmclient's built-in directory when that is
// unset.
//
// What comes back is the same thing a wp_drm_lease_v1 lease gives: an fd that
// is DRM master over the leased objects alone. Everything downstream -- the
// adopted-fd DrmDisplay, the three renderer tiers, on_revoke -- is the
// wayland-leased-drm code.
//
// The manager does not say when it revokes a lease (it does, handing it to
// another client under its -t option); the leased objects just go away, and
// every DRM call on them fails ENOENT. So a monitor asks the kernel what the
// fd still holds (drmModeGetLease) on a short tick and latches the revoke when
// the answer is nothing.

namespace homescreen::dlm {

// libdlmclient, behind a seam: a test stands in its own. The handle is the
// library's struct dlm_lease *.
struct Api {
  std::function<void*(const char* name)> get_lease;  // null + errno on error
  std::function<int(void* lease)> lease_fd;
  std::function<void(void* lease)> release_lease;  // also closes the fd
  // libdlmclient itself. Empty functions in a build without it.
  static Api Library();
};

enum class Error {
  kNone,
  kNoManager,          // nothing listening for leases in the socket directory
  kNoSuchLease,        // the manager is there, but not with that lease
  kDenied,             // EACCES: the socket directory, or the manager, refused
  kNoConnector,        // the lease holds no connector
  kConnectorNotFound,  // none of the leased connectors has the name asked for
  kFailed,             // anything else; detail says what
};
const char* ToString(Error e);

struct Config {
  std::string name;                      // "card0-HDMI-A-1"
  std::optional<std::string> connector;  // which leased connector, by name
  // Called once, on the monitor thread, when the lease is found revoked.
  std::function<void()> on_revoked;
  Api api = Api::Library();
  std::chrono::milliseconds poll{200};
};

class Hold {
 public:
  ~Hold();
  Hold(const Hold&) = delete;
  Hold& operator=(const Hold&) = delete;

  // DRM master over the leased objects. Owned by the lease: valid until this
  // Hold goes.
  [[nodiscard]] int fd() const noexcept { return fd_; }
  [[nodiscard]] uint32_t connector_id() const noexcept { return connector_id_; }
  [[nodiscard]] const std::string& connector_name() const noexcept {
    return connector_name_;
  }
  // The card node the lease is on ("/dev/dri/card0"), for logs and for the
  // card a view is on. Not opened: inside a container it may not exist.
  [[nodiscard]] const std::string& card_path() const noexcept {
    return card_path_;
  }
  [[nodiscard]] const std::string& lease_name() const noexcept {
    return lease_name_;
  }
  [[nodiscard]] bool revoked() const noexcept {
    return revoked_.load(std::memory_order_acquire);
  }

 private:
  friend struct Acquirer;
  Hold() = default;
  void Monitor(std::chrono::milliseconds poll);
  void LatchRevoked();

  Api api_;
  void* lease_ = nullptr;
  int fd_ = -1;
  uint32_t connector_id_ = 0;
  std::string connector_name_;
  std::string card_path_;
  std::string lease_name_;
  std::function<void()> on_revoked_;
  std::atomic<bool> revoked_{false};
  std::atomic<bool> stop_{false};
  int stop_fd_ = -1;
  std::unique_ptr<std::thread> monitor_;
};

struct Result {
  std::unique_ptr<Hold> hold;
  Error error = Error::kNone;
  std::string detail;  // for the log: the socket directory, errno, offers
};

// Ask the manager for the lease @p cfg names, and pick its connector: the one
// named, else the first connected, else the first. Blocks for the round trip
// to the manager's socket; on the platform thread at startup.
Result Acquire(const Config& cfg);

// The directory libdlmclient looks for lease sockets in: $DLM_RUNTIME_PATH,
// else the usual default. For messages only.
std::string SocketDirectory();

// Lease sockets in that directory, sorted: what the manager offers, when it is
// running and the directory is readable.
std::vector<std::string> OfferedLeases();

}  // namespace homescreen::dlm
