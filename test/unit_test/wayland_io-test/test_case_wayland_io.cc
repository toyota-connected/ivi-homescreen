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

#include "wayland/display_io.h"
#include "wayland/startup_sync.h"

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <unistd.h>
#include <asio/io_context.hpp>
#include <chrono>

namespace {
using namespace std::chrono_literals;

class DisplayIoTest : public testing::Test {
 protected:
  void SetUp() override {
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
    peer = pair[1];
    display = wl_display_connect_to_fd(pair[0]);
    ASSERT_NE(display, nullptr);
    io = std::make_shared<WaylandDisplayIo>(
        loop, display, [this] { ++events; },
        [this](int e) {
          ++failures;
          error = e;
        });
  }

  void TearDown() override {
    io.reset();
    if (display) {
      wl_display_disconnect(display);
    }
    if (peer >= 0) {
      close(peer);
    }
  }

  asio::io_context loop;
  int peer{-1};
  wl_display* display{};
  std::shared_ptr<WaylandDisplayIo> io;
  int failures{};
  int error{};
  int events{};
};

TEST_F(DisplayIoTest, DisconnectStopsOnce) {
  io->Arm();
  close(peer);
  peer = -1;
  loop.run_for(200ms);
  EXPECT_EQ(failures, 1);
  EXPECT_EQ(events, 0);
  EXPECT_TRUE(loop.stopped());
}

// The compositor sends its reason and closes; the flush that then fails must
// not hide it.
TEST_F(DisplayIoTest, ProtocolErrorIsReadAfterTheSocketCloses) {
  // wl_display.error(object 1, code 3 "implementation", "no")
  const uint32_t message[] = {1, 24u << 16, 1, 3, 3, 0x6f6e};
  ASSERT_EQ(write(peer, message, sizeof(message)),
            static_cast<ssize_t>(sizeof(message)));
  close(peer);
  peer = -1;
  auto* cb = wl_display_sync(display);
  ASSERT_NE(cb, nullptr);
  io->Arm();
  loop.run_for(200ms);
  EXPECT_EQ(failures, 1);
  EXPECT_EQ(error, EPROTO);
  wl_callback_destroy(cb);
}

TEST_F(DisplayIoTest, FlushRetriesWithoutIncomingEvents) {
  char data[4096]{};
  const int fd = wl_display_get_fd(display);
  while (send(fd, data, sizeof(data), MSG_DONTWAIT) > 0) {
  }
  ASSERT_EQ(errno, EAGAIN);
  auto* cb = wl_display_sync(display);
  ASSERT_NE(cb, nullptr);
  io->Arm();
  io->WithoutPendingRead([] {});
  while (recv(peer, data, sizeof(data), MSG_DONTWAIT) > 0) {
  }
  EXPECT_EQ(loop.run_for(100ms), 1u);
  EXPECT_GT(recv(peer, data, sizeof(data), MSG_DONTWAIT), 0);
  EXPECT_EQ(failures, 0);
  wl_callback_destroy(cb);
}

TEST_F(DisplayIoTest, TeardownCancelsPreparedReadAndDetachesSocket) {
  io->Arm();
  io->Stop();
  io.reset();
  loop.run_for(100ms);
  EXPECT_EQ(failures, 0);
  EXPECT_TRUE(loop.stopped());
  EXPECT_GE(wl_display_flush(display), 0);
}

TEST_F(DisplayIoTest, SilentRegistryTimesOutAndReleasesReader) {
  EXPECT_FALSE(ivi::StartupRoundtrip(display, 20ms));
  // A later dispatch must still be able to read from the same connection.
  io->Arm();
  close(peer);
  peer = -1;
  loop.run_for(100ms);
  EXPECT_EQ(failures, 1);
}

TEST_F(DisplayIoTest, BindingRequiresItsOwnEvent) {
  bool bound = false;
  EXPECT_FALSE(ivi::WaitForWayland(display, bound, 20ms));
  bound = true;
  EXPECT_TRUE(ivi::WaitForWayland(display, bound, 20ms));
}

TEST_F(DisplayIoTest, RegistrySyncAcceptsDone) {
  // First client-created object has ID 2. wl_callback.done carries a serial.
  const uint32_t done[] = {2, 12u << 16, 1};
  ASSERT_EQ(write(peer, done, sizeof(done)),
            static_cast<ssize_t>(sizeof(done)));
  EXPECT_TRUE(ivi::StartupRoundtrip(display, 200ms));
}

TEST_F(DisplayIoTest, UnrelatedEventsDoNotExtendBindingDeadline) {
  auto* cb = wl_display_sync(display);
  ASSERT_NE(cb, nullptr);
  bool called = false;
  static constexpr wl_callback_listener listener{
      [](void* data, wl_callback*, uint32_t) {
        *static_cast<bool*>(data) = true;
        usleep(200000);
      }};
  ASSERT_EQ(wl_callback_add_listener(cb, &listener, &called), 0);
  const uint32_t done[] = {wl_proxy_get_id(reinterpret_cast<wl_proxy*>(cb)),
                           12u << 16, 1};
  ASSERT_EQ(write(peer, done, sizeof(done)),
            static_cast<ssize_t>(sizeof(done)));
  const bool bound = false;
  const auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(ivi::WaitForWayland(display, bound, 300ms));
  EXPECT_TRUE(called);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 450ms);
  wl_callback_destroy(cb);
}
}  // namespace
