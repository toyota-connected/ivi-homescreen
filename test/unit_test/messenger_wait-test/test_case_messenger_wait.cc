// Copyright 2026 Toyota Connected North America
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>

#include <gtest/gtest.h>

#include "messenger_wait.h"

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

TEST(MessengerWait, ReturnsTheSendResult) {
  std::promise<bool> sent;
  auto result = sent.get_future();
  std::thread platform([&] {
    std::this_thread::sleep_for(30ms);
    sent.set_value(true);
  });
  EXPECT_TRUE(WaitForPostedSend(result, [] { return false; }, 5ms));
  platform.join();
}

TEST(MessengerWait, ReturnsAFailedSend) {
  std::promise<bool> sent;
  auto result = sent.get_future();
  sent.set_value(false);
  EXPECT_FALSE(WaitForPostedSend(result, [] { return false; }, 5ms));
}

// The hang this guards against: teardown has detached the engine and the
// platform thread never runs the post.  The wait must end, not block forever.
TEST(MessengerWait, GivesUpOnceTheEngineIsDetached) {
  std::promise<bool> never_sent;
  auto result = never_sent.get_future();
  std::atomic<bool> detached{false};
  std::thread teardown([&] {
    std::this_thread::sleep_for(40ms);
    detached = true;
  });
  const auto start = Clock::now();
  EXPECT_FALSE(WaitForPostedSend(result, [&] { return detached.load(); }, 5ms));
  EXPECT_LT(Clock::now() - start, 1s);
  teardown.join();
  never_sent.set_value(true);  // late completion is harmless
}

// The task was destroyed without running: its promise is broken.
TEST(MessengerWait, BrokenPromiseIsAFailedSend) {
  auto promise = std::make_unique<std::promise<bool>>();
  auto result = promise->get_future();
  promise.reset();
  EXPECT_FALSE(WaitForPostedSend(result, [] { return false; }, 5ms));
}

// A result that is ready wins over a detached engine: the send happened.
TEST(MessengerWait, ReadyResultIsReturnedEvenAfterDetach) {
  std::promise<bool> sent;
  auto result = sent.get_future();
  sent.set_value(true);
  EXPECT_TRUE(WaitForPostedSend(result, [] { return true; }, 5ms));
}

}  // namespace
