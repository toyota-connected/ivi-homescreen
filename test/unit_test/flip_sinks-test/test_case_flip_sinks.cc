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

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include <gtest/gtest.h>

#include "backend/drm_kms_egl/flip_sink.h"

namespace {

using namespace std::chrono_literals;

class CountingSink final : public IFlipSink {
 public:
  void OnFlipEvent(const unsigned int sequence,
                   unsigned int /*tv_sec*/,
                   unsigned int /*tv_usec*/) override {
    last_sequence.store(sequence);
    calls.fetch_add(1);
  }
  std::atomic<int> calls{0};
  std::atomic<unsigned int> last_sequence{0};
};

// Stays in its handler until let go.
class BlockingSink final : public IFlipSink {
 public:
  void OnFlipEvent(unsigned int /*sequence*/,
                   unsigned int /*tv_sec*/,
                   unsigned int /*tv_usec*/) override {
    entered.set_value();
    release.get_future().wait();
    finished.store(true);
  }
  std::promise<void> entered;
  std::promise<void> release;
  std::atomic<bool> finished{false};
};

TEST(FlipSinks, AnEventReachesTheSinkItNames) {
  CountingSink a;
  CountingSink b;
  FlipSinks::Add(&a);
  FlipSinks::Add(&b);
  EXPECT_TRUE(FlipSinks::Dispatch(static_cast<IFlipSink*>(&b), 7, 0, 0));
  EXPECT_EQ(a.calls.load(), 0);
  EXPECT_EQ(b.calls.load(), 1);
  EXPECT_EQ(b.last_sequence.load(), 7U);
  FlipSinks::Remove(&a);
  FlipSinks::Remove(&b);
}

TEST(FlipSinks, AnEventForARemovedSinkIsDropped) {
  CountingSink sink;
  FlipSinks::Add(&sink);
  FlipSinks::Remove(&sink);
  EXPECT_FALSE(FlipSinks::Dispatch(static_cast<IFlipSink*>(&sink), 1, 0, 0));
  EXPECT_EQ(sink.calls.load(), 0);
}

TEST(FlipSinks, AnEventForASinkNeverAddedIsDropped) {
  CountingSink sink;
  EXPECT_FALSE(FlipSinks::Dispatch(static_cast<IFlipSink*>(&sink), 1, 0, 0));
  EXPECT_FALSE(FlipSinks::Dispatch(nullptr, 1, 0, 0));
  EXPECT_EQ(sink.calls.load(), 0);
}

// What the destructors rely on: a handler already running has finished by the
// time Remove returns, so nothing it uses is freed under it.
TEST(FlipSinks, RemoveWaitsForARunningHandler) {
  BlockingSink sink;
  FlipSinks::Add(&sink);
  auto entered = sink.entered.get_future();
  std::thread reader([&sink]() {
    (void)FlipSinks::Dispatch(static_cast<IFlipSink*>(&sink), 1, 0, 0);
  });
  entered.wait();

  auto removed =
      std::async(std::launch::async, [&sink]() { FlipSinks::Remove(&sink); });
  EXPECT_EQ(removed.wait_for(50ms), std::future_status::timeout)
      << "Remove returned while the handler was still running";

  sink.release.set_value();
  removed.wait();
  EXPECT_TRUE(sink.finished.load());
  reader.join();
}

}  // namespace
