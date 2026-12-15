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

// Sends made on a thread other than the platform thread.  The sender must not
// wait for the platform thread, which may be waiting for the sender.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "flutter_desktop_engine_state.h"
#include "flutter_desktop_messenger.h"
#include "libflutter_engine.h"
#include "task_runner.h"

using namespace std::chrono_literals;

struct _FlutterPlatformMessageResponseHandle {
  FlutterDataCallback reply;
  void* user_data;
};

namespace {

// What the fake engine below does and saw.  Touched on the platform thread
// only, except where a test has joined it or waited for it first.
struct FakeEngine {
  std::vector<std::string> sent;
  FlutterEngineResult create_result = kSuccess;
  FlutterEngineResult send_result = kSuccess;
  int live_handles = 0;
  std::function<void()> during_send;
};
FakeEngine g_fake;

}  // namespace

extern "C" {

FLUTTER_EXPORT FlutterEngineResult FlutterPlatformMessageCreateResponseHandle(
    FLUTTER_API_SYMBOL(FlutterEngine) /* engine */,
    FlutterDataCallback data_callback,
    void* user_data,
    FlutterPlatformMessageResponseHandle** response_out) {
  if (g_fake.create_result == kSuccess) {
    ++g_fake.live_handles;
    *response_out =
        new FlutterPlatformMessageResponseHandle{data_callback, user_data};
  }
  return g_fake.create_result;
}

FLUTTER_EXPORT FlutterEngineResult FlutterPlatformMessageReleaseResponseHandle(
    FLUTTER_API_SYMBOL(FlutterEngine) /* engine */,
    FlutterPlatformMessageResponseHandle* response) {
  --g_fake.live_handles;
  delete response;
  return kSuccess;
}

FLUTTER_EXPORT FlutterEngineResult
FlutterEngineSendPlatformMessage(FLUTTER_API_SYMBOL(FlutterEngine) /* engine */,
                                 const FlutterPlatformMessage* message) {
  if (g_fake.during_send) {
    g_fake.during_send();
  }
  if (g_fake.send_result != kSuccess) {
    return g_fake.send_result;
  }
  g_fake.sent.push_back(
      std::string(message->channel) + ":" +
      std::string(message->message, message->message + message->message_size));
  if (message->response_handle != nullptr) {
    const uint8_t answer[] = {'o', 'k'};
    message->response_handle->reply(answer, sizeof(answer),
                                    message->response_handle->user_data);
  }
  return kSuccess;
}

FLUTTER_EXPORT uint64_t FlutterEngineGetCurrentTime() {
  return 0;
}

}  // extern "C"

namespace {

constexpr auto kSoon = 5s;

// Where a reply lands.
struct Reply {
  std::atomic<int> calls{0};
  std::string data;

  static void Callback(const uint8_t* data, size_t size, void* user_data) {
    auto* self = static_cast<Reply*>(user_data);
    self->data = size == 0 ? "" : std::string(data, data + size);
    ++self->calls;
  }
};

class MessengerSend : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(LibFlutterEngine::Load());
    g_fake = {};
    runner_ = std::make_unique<TaskRunner>("Platform", engine_);
    state_.flutter_engine = engine_;
    state_.platform_task_runner = runner_.get();
    messenger_ = FlutterDesktopMessengerAddRef(new FlutterDesktopMessenger());
    messenger_->SetEngine(&state_);
  }
  void TearDown() override {
    messenger_->SetEngine(nullptr);
    runner_.reset();
    FlutterDesktopMessengerRelease(messenger_);
    g_fake = {};
  }

  bool Send(const std::string& text, Reply* reply = nullptr) const {
    return FlutterDesktopMessengerSendWithReply(
        messenger_, "ch", reinterpret_cast<const uint8_t*>(text.data()),
        text.size(), reply != nullptr ? &Reply::Callback : nullptr, reply);
  }
  // Waits until the platform thread has run everything posted so far.
  void Drain() const {
    runner_->RunSync([] {});
  }
  // Keeps the platform thread busy until Unblock.
  void Block() {
    auto blocked = std::make_shared<std::promise<void>>();
    auto started = blocked->get_future();
    runner_->Post([blocked, gate = gate_.get_future().share()] {
      blocked->set_value();
      gate.wait();
    });
    started.wait();
  }
  void Unblock() { gate_.set_value(); }

  // A plugin's thread sends while it holds a lock that the plugin's handler
  // on the platform thread is waiting for.
  void SendHoldingALockThePlatformThreadWants(Reply* reply) {
    std::mutex plugin_lock;
    std::promise<void> held;
    std::promise<void> handler_running;
    std::promise<bool> returned;
    auto result = returned.get_future();
    std::thread plugin([&] {
      const std::scoped_lock lock(plugin_lock);
      held.set_value();
      handler_running.get_future().wait();
      returned.set_value(Send("event", reply));
    });
    held.get_future().wait();
    std::atomic<bool> handled{false};
    runner_->Post([&] {
      handler_running.set_value();
      const std::scoped_lock lock(plugin_lock);
      handled = true;
    });
    const bool in_time = result.wait_for(kSoon) == std::future_status::ready;
    EXPECT_TRUE(in_time) << "deadlock: the send waits for the platform "
                            "thread, which waits for the sender's lock";
    if (!in_time) {
      // Ends a wait that watches for teardown, so a failure is not a hang.
      messenger_->SetEngine(nullptr);
    }
    plugin.join();
    Drain();
    EXPECT_TRUE(handled);
    if (in_time) {
      EXPECT_TRUE(result.get());
      EXPECT_EQ(g_fake.sent, std::vector<std::string>{"ch:event"});
    }
  }

  int dummy_ = 0;
  FlutterEngine engine_ = reinterpret_cast<FlutterEngine>(&dummy_);
  FlutterDesktopEngineState state_;
  std::unique_ptr<TaskRunner> runner_;
  FlutterDesktopMessengerRef messenger_ = nullptr;
  std::promise<void> gate_;
};

TEST_F(MessengerSend, NoDeadlockWhenTheSendWantsNoReply) {
  SendHoldingALockThePlatformThreadWants(nullptr);
}

TEST_F(MessengerSend, NoDeadlockWhenTheSendWantsAReply) {
  Reply reply;
  SendHoldingALockThePlatformThreadWants(&reply);
  EXPECT_EQ(reply.calls, 1);
  EXPECT_EQ(reply.data, "ok");
}

TEST_F(MessengerSend, QueuedSendsKeepTheirOrderAndOwnTheirData) {
  Block();
  Reply reply;
  std::string text = "1";
  EXPECT_TRUE(Send(text));
  text = "2";
  EXPECT_TRUE(Send(text, &reply));
  text = "3";
  EXPECT_TRUE(Send(text));
  text = "x";
  EXPECT_EQ(reply.calls, 0);
  Unblock();
  Drain();
  EXPECT_EQ(g_fake.sent, (std::vector<std::string>{"ch:1", "ch:2", "ch:3"}));
  EXPECT_EQ(reply.calls, 1);
}

// The caller has been told the send is queued, so only the reply can tell it
// otherwise, and only the reply frees what the caller handed over.
TEST_F(MessengerSend, AQueuedSendThatFailsGetsAnEmptyReply) {
  Reply reply;
  reply.data = "unset";
  g_fake.send_result = kInternalInconsistency;
  EXPECT_TRUE(Send("a", &reply));
  EXPECT_TRUE(Send("no reply wanted"));
  Drain();
  EXPECT_EQ(reply.calls, 1);
  EXPECT_EQ(reply.data, "");
  EXPECT_EQ(g_fake.live_handles, 0);
}

TEST_F(MessengerSend, AQueuedSendWithoutAResponseHandleGetsAnEmptyReply) {
  Reply reply;
  g_fake.create_result = kInternalInconsistency;
  EXPECT_TRUE(Send("a", &reply));
  Drain();
  EXPECT_EQ(reply.calls, 1);
  EXPECT_TRUE(g_fake.sent.empty());
}

TEST_F(MessengerSend, AQueuedSendIsDroppedOnceTheEngineIsDetached) {
  Block();
  Reply reply;
  EXPECT_TRUE(Send("a", &reply));
  messenger_->SetEngine(nullptr);
  Unblock();
  Drain();
  EXPECT_TRUE(g_fake.sent.empty());
  EXPECT_EQ(reply.calls, 0);
  EXPECT_FALSE(Send("b", &reply));
}

// False tells the caller to free what the reply would use, so it must not be
// returned for a send the engine is still going to answer.
TEST_F(MessengerSend, TeardownDuringASendDoesNotReportItFailed) {
  std::promise<void> in_send;
  auto gate = gate_.get_future().share();
  g_fake.during_send = [&] {
    in_send.set_value();
    gate.wait();
  };
  Reply reply;
  auto result =
      std::async(std::launch::async, [&] { return Send("a", &reply); });
  in_send.get_future().wait();
  messenger_->SetEngine(nullptr);
  const bool sent = result.get();
  Unblock();
  Drain();
  EXPECT_EQ(reply.calls, 1);
  EXPECT_TRUE(sent);
}

TEST_F(MessengerSend, OnThePlatformThreadTheResultIsReturned) {
  Reply reply;
  EXPECT_TRUE(runner_->RunSync([&] { return Send("a", &reply); }));
  EXPECT_EQ(reply.calls, 1);
  g_fake.send_result = kInternalInconsistency;
  EXPECT_FALSE(runner_->RunSync([&] { return Send("b", &reply); }));
  // The caller was told, and frees its own data.
  EXPECT_EQ(reply.calls, 1);
  EXPECT_EQ(g_fake.live_handles, 0);
}

}  // namespace

int main(int argc, char** argv) {
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
