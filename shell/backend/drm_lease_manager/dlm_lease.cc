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

#include "backend/drm_lease_manager/dlm_lease.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <thread>
#include <utility>

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#if HAVE_DLMCLIENT
#include <dlmclient.h>
#endif

#include "logging/logging.h"

namespace homescreen::dlm {

namespace {

// libdlmclient's usual built-in directory (localstatedir/run/drm-lease-
// manager). Only for messages: the library uses its own.
constexpr char kDefaultSocketDirectory[] = "/var/run/drm-lease-manager";

// "cardN" from "cardN-<connector>", as a node path.
std::string CardFromLeaseName(const std::string& name) {
  const auto dash = name.find('-');
  if (dash == std::string::npos || dash == 0) {
    return {};
  }
  return "/dev/dri/" + name.substr(0, dash);
}

std::string ConnectorName(const drmModeConnector& c) {
  const char* type = drmModeGetConnectorTypeName(c.connector_type);
  return std::string(type != nullptr ? type : "Unknown") + "-" +
         std::to_string(c.connector_type_id);
}

std::string Join(const std::vector<std::string>& v) {
  std::string out;
  for (const auto& s : v) {
    out += out.empty() ? s : ", " + s;
  }
  return out;
}

}  // namespace

const char* ToString(const Error e) {
  switch (e) {
    case Error::kNone:
      return "none";
    case Error::kNoManager:
      return "no lease manager";
    case Error::kNoSuchLease:
      return "no such lease";
    case Error::kDenied:
      return "denied";
    case Error::kNoConnector:
      return "the lease holds no connector";
    case Error::kConnectorNotFound:
      return "connector not in the lease";
    case Error::kFailed:
      return "failed";
  }
  return "failed";
}

Api Api::Library() {
  Api api;
#if HAVE_DLMCLIENT
  api.get_lease = [](const char* name) -> void* { return dlm_get_lease(name); };
  api.lease_fd = [](void* lease) {
    return dlm_lease_fd(static_cast<dlm_lease*>(lease));
  };
  api.release_lease = [](void* lease) {
    dlm_release_lease(static_cast<dlm_lease*>(lease));
  };
#endif
  return api;
}

std::string SocketDirectory() {
  const char* env = std::getenv("DLM_RUNTIME_PATH");
  return env != nullptr && *env != '\0' ? env : kDefaultSocketDirectory;
}

std::vector<std::string> OfferedLeases() {
  std::vector<std::string> names;
  std::error_code ec;
  for (const auto& e :
       std::filesystem::directory_iterator(SocketDirectory(), ec)) {
    if (e.is_socket(ec)) {
      names.push_back(e.path().filename().string());
    }
  }
  std::sort(names.begin(), names.end());
  return names;
}

// The one place a Hold is built, so its private members stay so.
struct Acquirer {
  static Result Run(const Config& cfg);
};

Result Acquirer::Run(const Config& cfg) {
  Result r;
  if (!cfg.api.get_lease || !cfg.api.lease_fd || !cfg.api.release_lease) {
    r.error = Error::kFailed;
    r.detail = "this build has no libdlmclient";
    return r;
  }
  // libdlmclient joins the name to the socket directory as is, so a name with
  // a slash would reach a socket outside it.
  if (cfg.name.empty() || cfg.name.find('/') != std::string::npos) {
    r.error = Error::kNoSuchLease;
    r.detail = "'" + cfg.name + "' is not a lease name (<card>-<connector>)";
    return r;
  }
  const std::string dir = SocketDirectory();
  errno = 0;
  void* lease = cfg.api.get_lease(cfg.name.c_str());
  if (lease == nullptr) {
    const int err = errno;
    const std::vector<std::string> offered = OfferedLeases();
    if (err == ENOENT) {
      r.error = offered.empty() ? Error::kNoManager : Error::kNoSuchLease;
      r.detail = offered.empty()
                     ? "no lease sockets in " + dir +
                           " (is drm-lease-manager running, and is that "
                           "directory the one it uses? DLM_RUNTIME_PATH "
                           "sets it)"
                     : "not offered in " + dir + "; offered: " + Join(offered);
    } else if (err == EACCES || err == EPERM) {
      r.error = Error::kDenied;
      r.detail = "by the manager, or by the permissions on " + dir;
    } else {
      r.error = Error::kFailed;
      r.detail =
          std::string(std::strerror(err)) + " (socket directory " + dir + ")";
    }
    return r;
  }

  auto hold = std::unique_ptr<Hold>(new Hold());
  hold->api_ = cfg.api;
  hold->lease_ = lease;
  hold->fd_ = cfg.api.lease_fd(lease);
  hold->lease_name_ = cfg.name;
  hold->on_revoked_ = cfg.on_revoked;
  if (hold->fd_ < 0) {
    r.error = Error::kFailed;
    r.detail = "the lease came back without an fd";
    return r;  // ~Hold releases it
  }

  // The card: the node the fd is on, else the one the name says.
  if (char* node = drmGetDeviceNameFromFd2(hold->fd_); node != nullptr) {
    hold->card_path_ = node;
    std::free(node);
  } else {
    hold->card_path_ = CardFromLeaseName(cfg.name);
  }

  // The lease fd sees the leased objects alone.
  drmModeRes* res = drmModeGetResources(hold->fd_);
  std::vector<std::string> names;
  uint32_t first = 0;
  std::string first_name;
  uint32_t first_connected = 0;
  std::string first_connected_name;
  for (int i = 0; res != nullptr && i < res->count_connectors; ++i) {
    drmModeConnector* c = drmModeGetConnector(hold->fd_, res->connectors[i]);
    if (c == nullptr) {
      continue;
    }
    const std::string name = ConnectorName(*c);
    names.push_back(name);
    if (cfg.connector.has_value() && *cfg.connector == name) {
      hold->connector_id_ = c->connector_id;
      hold->connector_name_ = name;
    }
    if (first == 0) {
      first = c->connector_id;
      first_name = name;
    }
    if (first_connected == 0 && c->connection == DRM_MODE_CONNECTED) {
      first_connected = c->connector_id;
      first_connected_name = name;
    }
    drmModeFreeConnector(c);
  }
  if (res != nullptr) {
    drmModeFreeResources(res);
  }
  if (names.empty()) {
    r.error = Error::kNoConnector;
    r.detail = "lease '" + cfg.name + "' on " + hold->card_path_;
    return r;
  }
  if (cfg.connector.has_value()) {
    if (hold->connector_id_ == 0) {
      r.error = Error::kConnectorNotFound;
      r.detail = "'" + *cfg.connector + "' is not in lease '" + cfg.name +
                 "', which holds: " + Join(names);
      return r;
    }
  } else if (first_connected != 0) {
    hold->connector_id_ = first_connected;
    hold->connector_name_ = first_connected_name;
  } else {
    hold->connector_id_ = first;
    hold->connector_name_ = first_name;
  }

  hold->stop_fd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  Hold* h = hold.get();
  const std::chrono::milliseconds poll = cfg.poll;
  hold->monitor_ =
      std::make_unique<std::thread>([h, poll] { h->Monitor(poll); });
  ihs::log::info("[drm-lease-manager] lease '{}' on {}: connector {} (id {}){}",
                 cfg.name, hold->card_path_, hold->connector_name_,
                 hold->connector_id_,
                 names.size() > 1 ? ", of " + Join(names) : std::string());
  r.hold = std::move(hold);
  return r;
}

Result Acquire(const Config& cfg) {
  return Acquirer::Run(cfg);
}

void Hold::Monitor(const std::chrono::milliseconds poll) {
  while (!stop_.load(std::memory_order_acquire)) {
    if (drmModeObjectListPtr list = drmModeGetLease(fd_); list != nullptr) {
      const bool empty = list->count == 0;
      drmFree(list);
      if (empty) {
        LatchRevoked();
        return;
      }
    } else if (errno != EINTR) {
      // The kernel no longer answers for this fd as a lessee.
      LatchRevoked();
      return;
    }
    if (stop_fd_ >= 0) {
      pollfd p{stop_fd_, POLLIN, 0};
      (void)::poll(&p, 1, static_cast<int>(poll.count()));
    } else {
      std::this_thread::sleep_for(poll);
    }
  }
}

void Hold::LatchRevoked() {
  if (revoked_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  ihs::log::warn(
      "[drm-lease-manager] lease '{}' revoked: the manager took connector {} "
      "back (handed to another client, or the manager exited). Commits are "
      "gated from here.",
      lease_name_, connector_name_);
  if (on_revoked_) {
    on_revoked_();
  }
}

Hold::~Hold() {
  if (monitor_ && monitor_->joinable()) {
    stop_.store(true, std::memory_order_release);
    if (stop_fd_ >= 0) {
      const uint64_t one = 1;
      [[maybe_unused]] const ssize_t w = ::write(stop_fd_, &one, sizeof(one));
    }
    monitor_->join();
  }
  if (stop_fd_ >= 0) {
    ::close(stop_fd_);
  }
  // Closes the fd too, and tells the manager the lease is free again.
  if (lease_ != nullptr && api_.release_lease) {
    api_.release_lease(lease_);
  }
}

}  // namespace homescreen::dlm
