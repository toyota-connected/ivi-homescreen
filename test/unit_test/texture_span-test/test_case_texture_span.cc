// Copyright 2026 Toyota Connected North America
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <chrono>
#include <future>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "flutter_desktop_texture_registrar.h"
#include "texture_span.h"

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// A plugin thread making its context current: the backend call succeeds.
void OpenSpan(FlutterDesktopTextureRegistrar* reg) {
  ASSERT_TRUE(TextureSpanEnterMake(reg));
  TextureSpanLeaveMake(reg, true);
}

void CloseSpan(FlutterDesktopTextureRegistrar* reg) {
  ASSERT_TRUE(TextureSpanEnterClear(reg));
  TextureSpanLeaveClear(reg);
}

TEST(TextureSpan, ShutdownWithNothingOpenReturnsAtOnce) {
  FlutterDesktopTextureRegistrar reg{};
  OpenSpan(&reg);
  CloseSpan(&reg);

  const auto start = Clock::now();
  EXPECT_TRUE(BeginTextureShutdown(&reg, 2s));
  EXPECT_LT(Clock::now() - start, 100ms);
  EXPECT_TRUE(reg.shutting_down.load());
}

TEST(TextureSpan, ShutdownWaitsForAnOpenSpanToClose) {
  FlutterDesktopTextureRegistrar reg{};
  OpenSpan(&reg);

  const auto start = Clock::now();
  auto shutdown = std::async(std::launch::async,
                             [&] { return BeginTextureShutdown(&reg, 5s); });
  // Still waiting: the span is open.
  EXPECT_EQ(shutdown.wait_for(100ms), std::future_status::timeout);

  // The plugin thread finishes its frame.  Its clear is allowed even though
  // shutdown has begun; that is what lets the wait end.
  CloseSpan(&reg);
  ASSERT_EQ(shutdown.wait_for(2s), std::future_status::ready);
  EXPECT_TRUE(shutdown.get());
  EXPECT_GE(Clock::now() - start, 100ms);
}

TEST(TextureSpan, ShutdownWaitsForAMakeCallInProgress) {
  FlutterDesktopTextureRegistrar reg{};
  // The plugin thread is inside the backend's TextureMakeCurrent.
  ASSERT_TRUE(TextureSpanEnterMake(&reg));

  auto shutdown = std::async(std::launch::async,
                             [&] { return BeginTextureShutdown(&reg, 5s); });
  EXPECT_EQ(shutdown.wait_for(100ms), std::future_status::timeout);

  // The make succeeds, which opens a span; shutdown keeps waiting for its
  // clear.
  TextureSpanLeaveMake(&reg, true);
  EXPECT_EQ(shutdown.wait_for(100ms), std::future_status::timeout);

  CloseSpan(&reg);
  ASSERT_EQ(shutdown.wait_for(2s), std::future_status::ready);
  EXPECT_TRUE(shutdown.get());
}

TEST(TextureSpan, FailedMakeOpensNoSpan) {
  FlutterDesktopTextureRegistrar reg{};
  ASSERT_TRUE(TextureSpanEnterMake(&reg));
  TextureSpanLeaveMake(&reg, false);

  const auto start = Clock::now();
  EXPECT_TRUE(BeginTextureShutdown(&reg, 2s));
  EXPECT_LT(Clock::now() - start, 100ms);
}

TEST(TextureSpan, ShutdownGivesUpAtItsTimeout) {
  FlutterDesktopTextureRegistrar reg{};
  OpenSpan(&reg);  // never closed

  const auto start = Clock::now();
  EXPECT_FALSE(BeginTextureShutdown(&reg, 150ms));
  const auto elapsed = Clock::now() - start;
  EXPECT_GE(elapsed, 150ms);
  EXPECT_LT(elapsed, 2s);
}

TEST(TextureSpan, NoNewSpanAfterShutdown) {
  FlutterDesktopTextureRegistrar reg{};
  EXPECT_TRUE(BeginTextureShutdown(&reg, 1s));
  EXPECT_FALSE(TextureSpanEnterMake(&reg));
}

TEST(TextureSpan, ClearWithNoOpenSpanIsRefusedAfterShutdown) {
  FlutterDesktopTextureRegistrar reg{};
  // Before shutdown a stray clear still reaches the backend, as it always
  // has.
  ASSERT_TRUE(TextureSpanEnterClear(&reg));
  TextureSpanLeaveClear(&reg);

  EXPECT_TRUE(BeginTextureShutdown(&reg, 1s));
  EXPECT_FALSE(TextureSpanEnterClear(&reg));
}

TEST(TextureSpan, ManyThreadsDrainBeforeShutdownReturns) {
  FlutterDesktopTextureRegistrar reg{};
  constexpr int kThreads = 8;
  std::promise<void> go;
  std::shared_future<void> start = go.get_future().share();
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&, start] {
      start.wait();
      // Each thread renders a few frames, stopping once shutdown refuses it.
      for (int frame = 0; frame < 1000; ++frame) {
        if (!TextureSpanEnterMake(&reg)) {
          return;
        }
        TextureSpanLeaveMake(&reg, true);
        std::this_thread::sleep_for(100us);
        ASSERT_TRUE(TextureSpanEnterClear(&reg));
        TextureSpanLeaveClear(&reg);
      }
    });
  }
  go.set_value();
  std::this_thread::sleep_for(20ms);
  EXPECT_TRUE(BeginTextureShutdown(&reg, 5s));
  {
    std::scoped_lock lock(reg.span_mutex);
    EXPECT_EQ(reg.open_spans, 0);
    EXPECT_EQ(reg.in_calls, 0);
  }
  for (auto& t : threads) {
    t.join();
  }
}

TEST(TextureSpan, ShutdownWaitsForWorkInProgress) {
  FlutterDesktopTextureRegistrar reg{};
  ASSERT_TRUE(TextureWorkBegin(&reg));  // a Vulkan upload, say

  auto shutdown = std::async(std::launch::async,
                             [&] { return BeginTextureShutdown(&reg, 5s); });
  EXPECT_EQ(shutdown.wait_for(100ms), std::future_status::timeout);

  TextureWorkEnd(&reg);
  ASSERT_EQ(shutdown.wait_for(2s), std::future_status::ready);
  EXPECT_TRUE(shutdown.get());
}

TEST(TextureSpan, NoWorkAfterShutdown) {
  FlutterDesktopTextureRegistrar reg{};
  EXPECT_TRUE(BeginTextureShutdown(&reg, 1s));
  EXPECT_FALSE(TextureWorkBegin(&reg));
}

}  // namespace
