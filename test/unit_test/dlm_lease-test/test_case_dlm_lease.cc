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

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <gtest/gtest.h>

namespace dlm = homescreen::dlm;

namespace {

// DLM_RUNTIME_PATH pointed at a fresh directory for one test.
class SocketDir {
 public:
  SocketDir() {
    char tmpl[] = "/tmp/ihs-dlm-test-XXXXXX";
    const char* d = mkdtemp(tmpl);
    path_ = d != nullptr ? d : "";
    if (const char* old = std::getenv("DLM_RUNTIME_PATH"); old != nullptr) {
      old_ = old;
    }
    setenv("DLM_RUNTIME_PATH", path_.c_str(), 1);
  }
  ~SocketDir() {
    for (const int fd : fds_) {
      ::close(fd);
    }
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
    if (old_.has_value()) {
      setenv("DLM_RUNTIME_PATH", old_->c_str(), 1);
    } else {
      unsetenv("DLM_RUNTIME_PATH");
    }
  }
  SocketDir(const SocketDir&) = delete;
  SocketDir& operator=(const SocketDir&) = delete;

  // A bound socket, as the manager makes one per lease.
  void Offer(const std::string& name) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(fd, 0);
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    const std::string p = path_ + "/" + name;
    ASSERT_LT(p.size(), sizeof(sa.sun_path));
    std::memcpy(sa.sun_path, p.c_str(), p.size() + 1);
    ASSERT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)), 0);
    fds_.push_back(fd);
  }

  [[nodiscard]] const std::string& path() const { return path_; }

 private:
  std::string path_;
  std::optional<std::string> old_;
  std::vector<int> fds_;
};

// A libdlmclient whose dlm_get_lease fails with @p err.
dlm::Api FailingApi(const int err) {
  dlm::Api api;
  api.get_lease = [err](const char*) -> void* {
    errno = err;
    return nullptr;
  };
  api.lease_fd = [](void*) { return -1; };
  api.release_lease = [](void*) {};
  return api;
}

dlm::Config Named(const std::string& name, dlm::Api api) {
  dlm::Config c;
  c.name = name;
  c.api = std::move(api);
  return c;
}

}  // namespace

TEST(DlmLease, WithoutTheLibraryItFails) {
  const auto r = dlm::Acquire(Named("card0-HDMI-A-1", dlm::Api{}));
  EXPECT_EQ(r.hold, nullptr);
  EXPECT_EQ(r.error, dlm::Error::kFailed);
  EXPECT_NE(r.detail.find("libdlmclient"), std::string::npos);
}

TEST(DlmLease, ANameMustStayInTheSocketDirectory) {
  int calls = 0;
  dlm::Api api = FailingApi(ENOENT);
  api.get_lease = [&](const char*) -> void* {
    ++calls;
    return nullptr;
  };
  for (const char* name : {"", "../card0-HDMI-A-1", "/run/x"}) {
    const auto r = dlm::Acquire(Named(name, api));
    EXPECT_EQ(r.error, dlm::Error::kNoSuchLease) << name;
  }
  EXPECT_EQ(calls, 0);
}

TEST(DlmLease, NoSocketsMeansNoManager) {
  SocketDir dir;
  const auto r = dlm::Acquire(Named("card0-HDMI-A-1", FailingApi(ENOENT)));
  EXPECT_EQ(r.hold, nullptr);
  EXPECT_EQ(r.error, dlm::Error::kNoManager);
  EXPECT_NE(r.detail.find(dir.path()), std::string::npos);
}

TEST(DlmLease, AnUnofferedLeaseListsTheOffers) {
  SocketDir dir;
  dir.Offer("card0-HDMI-A-2");
  dir.Offer("card0-HDMI-A-1");
  const auto r = dlm::Acquire(Named("card0-DSI-1", FailingApi(ENOENT)));
  EXPECT_EQ(r.error, dlm::Error::kNoSuchLease);
  EXPECT_NE(r.detail.find("card0-HDMI-A-1, card0-HDMI-A-2"), std::string::npos)
      << r.detail;
  EXPECT_EQ(dlm::OfferedLeases(),
            (std::vector<std::string>{"card0-HDMI-A-1", "card0-HDMI-A-2"}));
}

TEST(DlmLease, AccessDeniedIsItsOwnError) {
  SocketDir dir;
  const auto r = dlm::Acquire(Named("card0-HDMI-A-1", FailingApi(EACCES)));
  EXPECT_EQ(r.error, dlm::Error::kDenied);
}

TEST(DlmLease, AnyOtherErrnoIsReported) {
  SocketDir dir;
  const auto r =
      dlm::Acquire(Named("card0-HDMI-A-1", FailingApi(ECONNREFUSED)));
  EXPECT_EQ(r.error, dlm::Error::kFailed);
  EXPECT_NE(r.detail.find(std::strerror(ECONNREFUSED)), std::string::npos);
}

TEST(DlmLease, ALeaseWithoutAnFdIsReleased) {
  int token = 0;
  int released = 0;
  dlm::Api api;
  api.get_lease = [&](const char*) -> void* { return &token; };
  api.lease_fd = [](void*) { return -1; };
  api.release_lease = [&](void* l) {
    EXPECT_EQ(l, &token);
    ++released;
  };
  const auto r = dlm::Acquire(Named("card0-HDMI-A-1", api));
  EXPECT_EQ(r.hold, nullptr);
  EXPECT_EQ(r.error, dlm::Error::kFailed);
  EXPECT_EQ(released, 1);
}

namespace {

// A real lease of one connector and a CRTC on a vkms card, standing in for
// what the manager hands out. Skips without vkms + DRM master.
class VkmsDlm : public ::testing::Test {
 protected:
  void SetUp() override {
    for (int i = 0; i < 8 && card_fd_ < 0; ++i) {
      const std::string path = "/dev/dri/card" + std::to_string(i);
      const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
      if (fd < 0) {
        continue;
      }
      drmVersionPtr v = drmGetVersion(fd);
      const bool vkms =
          v != nullptr && v->name != nullptr && std::string(v->name) == "vkms";
      if (v != nullptr) {
        drmFreeVersion(v);
      }
      if (!vkms || (drmIsMaster(fd) == 0 && drmSetMaster(fd) != 0)) {
        ::close(fd);
        continue;
      }
      card_fd_ = fd;
      card_name_ = "card" + std::to_string(i);
    }
    if (card_fd_ < 0) {
      GTEST_SKIP() << "no vkms card this process can be DRM master on";
    }
    drmModeRes* res = drmModeGetResources(card_fd_);
    ASSERT_NE(res, nullptr);
    for (int i = 0; i < res->count_connectors && connector_id_ == 0; ++i) {
      drmModeConnector* c = drmModeGetConnector(card_fd_, res->connectors[i]);
      if (c != nullptr && c->connection == DRM_MODE_CONNECTED) {
        connector_id_ = c->connector_id;
        connector_name_ =
            std::string(drmModeGetConnectorTypeName(c->connector_type)) + "-" +
            std::to_string(c->connector_type_id);
      }
      drmModeFreeConnector(c);
    }
    const uint32_t crtc = res->count_crtcs > 0 ? res->crtcs[0] : 0;
    drmModeFreeResources(res);
    if (connector_id_ == 0 || crtc == 0) {
      GTEST_SKIP() << "vkms has no connected connector and CRTC";
    }
    uint32_t objects[2] = {connector_id_, crtc};
    lease_fd_ =
        drmModeCreateLease(card_fd_, objects, 2, O_CLOEXEC, &lessee_id_);
    ASSERT_GE(lease_fd_, 0) << std::strerror(-lease_fd_);
  }

  void TearDown() override {
    if (lease_fd_ >= 0 && !released_.load()) {
      ::close(lease_fd_);
    }
    if (card_fd_ >= 0) {
      ::close(card_fd_);
    }
  }

  // libdlmclient over the vkms lease: release closes the fd, as the real one
  // does.
  dlm::Api Api() {
    dlm::Api api;
    api.get_lease = [this](const char*) -> void* { return &token_; };
    api.lease_fd = [this](void*) { return lease_fd_; };
    api.release_lease = [this](void*) {
      ++release_count_;
      released_.store(true);
      ::close(lease_fd_);
    };
    return api;
  }

  int card_fd_ = -1;
  int lease_fd_ = -1;
  uint32_t lessee_id_ = 0;
  uint32_t connector_id_ = 0;
  std::string card_name_;
  std::string connector_name_;
  int token_ = 0;
  std::atomic<int> release_count_{0};
  std::atomic<bool> released_{false};
};

}  // namespace

TEST_F(VkmsDlm, PicksTheLeasedConnectorAndReleasesOnce) {
  {
    auto r = dlm::Acquire(Named(card_name_ + "-" + connector_name_, Api()));
    ASSERT_NE(r.hold, nullptr) << r.detail;
    EXPECT_EQ(r.hold->fd(), lease_fd_);
    EXPECT_EQ(r.hold->connector_id(), connector_id_);
    EXPECT_EQ(r.hold->connector_name(), connector_name_);
    EXPECT_EQ(r.hold->card_path(), "/dev/dri/" + card_name_);
    EXPECT_FALSE(r.hold->revoked());
    EXPECT_EQ(release_count_.load(), 0);
  }
  EXPECT_EQ(release_count_.load(), 1);
}

TEST_F(VkmsDlm, AConnectorNotInTheLeaseIsRefused) {
  auto cfg = Named(card_name_ + "-" + connector_name_, Api());
  cfg.connector = "HDMI-A-9";
  const auto r = dlm::Acquire(cfg);
  EXPECT_EQ(r.hold, nullptr);
  EXPECT_EQ(r.error, dlm::Error::kConnectorNotFound);
  EXPECT_NE(r.detail.find(connector_name_), std::string::npos) << r.detail;
  EXPECT_EQ(release_count_.load(), 1);
}

TEST_F(VkmsDlm, ARevokeIsSeenAndReportedOnce) {
  std::atomic<int> calls{0};
  auto cfg = Named(card_name_ + "-" + connector_name_, Api());
  cfg.poll = std::chrono::milliseconds(10);
  cfg.on_revoked = [&] { ++calls; };
  auto r = dlm::Acquire(cfg);
  ASSERT_NE(r.hold, nullptr) << r.detail;

  // What the manager does on a transfer, or when it exits.
  ASSERT_EQ(drmModeRevokeLease(card_fd_, lessee_id_), 0);
  for (int i = 0; i < 200 && !r.hold->revoked(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_TRUE(r.hold->revoked());
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_EQ(calls.load(), 1);
}

TEST_F(VkmsDlm, TeardownStopsTheMonitorPromptly) {
  auto cfg = Named(card_name_ + "-" + connector_name_, Api());
  cfg.poll = std::chrono::seconds(30);
  auto r = dlm::Acquire(cfg);
  ASSERT_NE(r.hold, nullptr) << r.detail;
  const auto t0 = std::chrono::steady_clock::now();
  r.hold.reset();
  EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(1));
  EXPECT_EQ(release_count_.load(), 1);
}
