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

#include <cstdint>
#include <cstring>
#include <future>
#include <mutex>

#include "gtest/gtest.h"

#include "backend/vulkan/queue_interposer.h"

using ihs::vulkan::QueueInterposer;

namespace {

template <typename T>
T Handle(const uintptr_t value) {
  return reinterpret_cast<T>(value);
}

// True when another thread cannot take @p mutex right now, i.e. it is held.
bool HeldElsewhere(std::mutex& mutex) {
  return std::async(std::launch::async,
                    [&mutex] {
                      if (!mutex.try_lock()) {
                        return true;
                      }
                      mutex.unlock();
                      return false;
                    })
      .get();
}

// Fake driver vkDeviceWaitIdle: samples the lock state of the mutexes under
// test while it "runs".
std::mutex* g_watch_a = nullptr;
std::mutex* g_watch_b = nullptr;
bool g_a_held = false;
bool g_b_held = false;
int g_calls = 0;

VKAPI_ATTR VkResult VKAPI_CALL FakeDeviceWaitIdle(VkDevice /*device*/) {
  ++g_calls;
  g_a_held = g_watch_a != nullptr && HeldElsewhere(*g_watch_a);
  g_b_held = g_watch_b != nullptr && HeldElsewhere(*g_watch_b);
  return VK_SUCCESS;
}

// Fake driver for the queue idle. Each proc records what it was called with
// and whether the queue's mutex (g_watch_a) was held at the time.
struct IdleLog {
  int idle_calls = 0;
  bool idle_held = false;
  int submit_calls = 0;
  bool submit_held = false;
  uint32_t submit_count = 99;
  VkFence submit_fence = VK_NULL_HANDLE;
  VkQueue submit_queue = VK_NULL_HANDLE;
  int wait_calls = 0;
  bool wait_held = false;
  VkDevice wait_device = VK_NULL_HANDLE;
  VkFence wait_fence = VK_NULL_HANDLE;
  int created = 0;
  int destroyed = 0;
};
IdleLog g_idle;
bool g_have_fence_procs = true;
VkResult g_submit_result = VK_SUCCESS;
VkResult g_wait_result = VK_SUCCESS;

bool WatchedHeld() {
  return g_watch_a != nullptr && HeldElsewhere(*g_watch_a);
}

VKAPI_ATTR VkResult VKAPI_CALL FakeQueueWaitIdle(VkQueue /*queue*/) {
  ++g_idle.idle_calls;
  g_idle.idle_held = WatchedHeld();
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL FakeQueueSubmit(VkQueue queue,
                                               uint32_t count,
                                               const VkSubmitInfo* /*submits*/,
                                               VkFence fence) {
  ++g_idle.submit_calls;
  g_idle.submit_held = WatchedHeld();
  g_idle.submit_queue = queue;
  g_idle.submit_count = count;
  g_idle.submit_fence = fence;
  return g_submit_result;
}

VKAPI_ATTR VkResult VKAPI_CALL
FakeCreateFence(VkDevice /*device*/,
                const VkFenceCreateInfo* /*info*/,
                const VkAllocationCallbacks* /*allocator*/,
                VkFence* fence) {
  ++g_idle.created;
  *fence = Handle<VkFence>(0xfe0ce);
  return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL FakeWaitForFences(VkDevice device,
                                                 uint32_t /*count*/,
                                                 const VkFence* fences,
                                                 VkBool32 /*wait_all*/,
                                                 uint64_t /*timeout*/) {
  ++g_idle.wait_calls;
  g_idle.wait_held = WatchedHeld();
  g_idle.wait_device = device;
  g_idle.wait_fence = fences[0];
  return g_wait_result;
}

VKAPI_ATTR void VKAPI_CALL
FakeDestroyFence(VkDevice /*device*/,
                 VkFence /*fence*/,
                 const VkAllocationCallbacks* /*allocator*/) {
  ++g_idle.destroyed;
}

PFN_vkVoidFunction FakeIdleProc(const char* name) {
  if (std::strcmp(name, "vkQueueWaitIdle") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(FakeQueueWaitIdle);
  }
  if (std::strcmp(name, "vkQueueSubmit") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(FakeQueueSubmit);
  }
  if (!g_have_fence_procs) {
    return nullptr;
  }
  if (std::strcmp(name, "vkCreateFence") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(FakeCreateFence);
  }
  if (std::strcmp(name, "vkWaitForFences") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(FakeWaitForFences);
  }
  if (std::strcmp(name, "vkDestroyFence") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(FakeDestroyFence);
  }
  return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL FakeGdpa(VkDevice /*device*/,
                                                  const char* name) {
  if (std::strcmp(name, "vkDeviceWaitIdle") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(FakeDeviceWaitIdle);
  }
  return FakeIdleProc(name);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL FakeGipa(VkInstance /*instance*/,
                                                  const char* name) {
  if (std::strcmp(name, "vkDeviceWaitIdle") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(FakeDeviceWaitIdle);
  }
  if (auto* proc = FakeIdleProc(name)) {
    return proc;
  }
  if (std::strcmp(name, "vkGetDeviceProcAddr") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(FakeGdpa);
  }
  return nullptr;
}

class QueueInterposerDeviceIdle : public ::testing::Test {
 protected:
  void SetUp() override {
    g_watch_a = &mutex_a_;
    g_watch_b = &mutex_b_;
    g_a_held = g_b_held = false;
    g_calls = 0;
  }
  void TearDown() override {
    for (const uintptr_t q : {0x101u, 0x102u, 0x201u}) {
      QueueInterposer::UnregisterQueue(Handle<VkQueue>(q));
    }
    g_watch_a = g_watch_b = nullptr;
  }

  const VkDevice device_a_ = Handle<VkDevice>(0x100);
  const VkDevice device_b_ = Handle<VkDevice>(0x200);
  std::mutex mutex_a_;
  std::mutex mutex_b_;
};

TEST_F(QueueInterposerDeviceIdle, HoldsTheDevicesQueueLockOnly) {
  QueueInterposer::RegisterQueue(device_a_, Handle<VkQueue>(0x101), &mutex_a_);
  QueueInterposer::RegisterQueue(device_b_, Handle<VkQueue>(0x201), &mutex_b_);

  EXPECT_EQ(QueueInterposer::DeviceWaitIdle(device_a_, FakeDeviceWaitIdle),
            VK_SUCCESS);
  EXPECT_EQ(g_calls, 1);
  EXPECT_TRUE(g_a_held);
  EXPECT_FALSE(g_b_held);
  EXPECT_FALSE(HeldElsewhere(mutex_a_));  // released afterwards
}

TEST_F(QueueInterposerDeviceIdle, QueuesSharingOneMutexLockItOnce) {
  QueueInterposer::RegisterQueue(device_a_, Handle<VkQueue>(0x101), &mutex_a_);
  QueueInterposer::RegisterQueue(device_a_, Handle<VkQueue>(0x102), &mutex_a_);

  // A double lock of a std::mutex would deadlock here.
  EXPECT_EQ(QueueInterposer::DeviceWaitIdle(device_a_, FakeDeviceWaitIdle),
            VK_SUCCESS);
  EXPECT_TRUE(g_a_held);
}

TEST_F(QueueInterposerDeviceIdle, HoldsEveryQueueOfTheDevice) {
  QueueInterposer::RegisterQueue(device_a_, Handle<VkQueue>(0x101), &mutex_a_);
  QueueInterposer::RegisterQueue(device_a_, Handle<VkQueue>(0x102), &mutex_b_);

  QueueInterposer::DeviceWaitIdle(device_a_, FakeDeviceWaitIdle);
  EXPECT_TRUE(g_a_held);
  EXPECT_TRUE(g_b_held);
}

TEST_F(QueueInterposerDeviceIdle, UnregisteredDevicePassesThrough) {
  EXPECT_EQ(QueueInterposer::DeviceWaitIdle(device_a_, FakeDeviceWaitIdle),
            VK_SUCCESS);
  EXPECT_EQ(g_calls, 1);
  EXPECT_FALSE(g_a_held);
}

TEST_F(QueueInterposerDeviceIdle, InterposedProcTakesTheLock) {
  QueueInterposer::RegisterQueue(device_a_, Handle<VkQueue>(0x101), &mutex_a_);

  const auto proc = reinterpret_cast<PFN_vkDeviceWaitIdle>(
      QueueInterposer::Interpose(VK_NULL_HANDLE, "vkDeviceWaitIdle", FakeGipa));
  ASSERT_NE(proc, nullptr);
  EXPECT_NE(proc, &FakeDeviceWaitIdle);  // a trampoline, not the raw proc

  EXPECT_EQ(proc(device_a_), VK_SUCCESS);
  EXPECT_EQ(g_calls, 1);
  EXPECT_TRUE(g_a_held);
}

TEST_F(QueueInterposerDeviceIdle, InterposedThroughDeviceProcAddr) {
  QueueInterposer::RegisterQueue(device_a_, Handle<VkQueue>(0x101), &mutex_a_);

  // The Skia path: device procs come from a vkGetDeviceProcAddr obtained from
  // the instance callback.
  const auto gdpa =
      reinterpret_cast<PFN_vkGetDeviceProcAddr>(QueueInterposer::Interpose(
          VK_NULL_HANDLE, "vkGetDeviceProcAddr", FakeGipa));
  ASSERT_NE(gdpa, nullptr);
  const auto proc = reinterpret_cast<PFN_vkDeviceWaitIdle>(
      gdpa(device_a_, "vkDeviceWaitIdle"));
  ASSERT_NE(proc, nullptr);
  EXPECT_NE(proc, &FakeDeviceWaitIdle);

  EXPECT_EQ(proc(device_a_), VK_SUCCESS);
  EXPECT_EQ(g_calls, 1);
  EXPECT_TRUE(g_a_held);
}

}  // namespace

// vkQueueWaitIdle through the interposer: the wait is on a fence, outside the
// queue's mutex; only the empty submit that carries the fence is inside it.
class QueueInterposerQueueIdle : public ::testing::Test {
 protected:
  void SetUp() override {
    g_watch_a = &mutex_;
    g_idle = IdleLog{};
    g_have_fence_procs = true;
    g_submit_result = VK_SUCCESS;
    g_wait_result = VK_SUCCESS;
  }
  void TearDown() override {
    QueueInterposer::UnregisterQueue(queue_);
    g_watch_a = nullptr;
  }

  static PFN_vkQueueWaitIdle Interposed() {
    return reinterpret_cast<PFN_vkQueueWaitIdle>(QueueInterposer::Interpose(
        VK_NULL_HANDLE, "vkQueueWaitIdle", FakeGipa));
  }

  const VkDevice device_ = Handle<VkDevice>(0x300);
  const VkQueue queue_ = Handle<VkQueue>(0x301);
  std::mutex mutex_;
};

TEST_F(QueueInterposerQueueIdle, WaitsOnAFenceOutsideTheLock) {
  QueueInterposer::RegisterQueue(device_, queue_, &mutex_);
  const auto idle = Interposed();
  ASSERT_NE(idle, nullptr);
  EXPECT_NE(idle, &FakeQueueWaitIdle);

  EXPECT_EQ(idle(queue_), VK_SUCCESS);

  // One submit of no batches, carrying the fence, with the queue locked.
  EXPECT_EQ(g_idle.submit_calls, 1);
  EXPECT_TRUE(g_idle.submit_held);
  EXPECT_EQ(g_idle.submit_queue, queue_);
  EXPECT_EQ(g_idle.submit_count, 0U);
  EXPECT_NE(g_idle.submit_fence, VkFence{VK_NULL_HANDLE});
  // The wait, on that fence and the queue's device, with the queue free.
  EXPECT_EQ(g_idle.wait_calls, 1);
  EXPECT_FALSE(g_idle.wait_held);
  EXPECT_EQ(g_idle.wait_device, device_);
  EXPECT_EQ(g_idle.wait_fence, g_idle.submit_fence);
  // The driver's own idle is not called, and the fence does not leak.
  EXPECT_EQ(g_idle.idle_calls, 0);
  EXPECT_EQ(g_idle.created, 1);
  EXPECT_EQ(g_idle.destroyed, 1);
}

TEST_F(QueueInterposerQueueIdle, ReportsTheWaitsResult) {
  QueueInterposer::RegisterQueue(device_, queue_, &mutex_);
  g_wait_result = VK_ERROR_DEVICE_LOST;
  EXPECT_EQ(Interposed()(queue_), VK_ERROR_DEVICE_LOST);
  EXPECT_EQ(g_idle.destroyed, 1);
}

TEST_F(QueueInterposerQueueIdle, AFailedSubmitFallsBackToTheLockedIdle) {
  QueueInterposer::RegisterQueue(device_, queue_, &mutex_);
  g_submit_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
  EXPECT_EQ(Interposed()(queue_), VK_SUCCESS);
  EXPECT_EQ(g_idle.wait_calls, 0);
  EXPECT_EQ(g_idle.idle_calls, 1);
  EXPECT_TRUE(g_idle.idle_held);
  EXPECT_EQ(g_idle.destroyed, 1) << "the unsubmitted fence is destroyed";
}

TEST_F(QueueInterposerQueueIdle, WithoutFenceProcsItIdlesUnderTheLock) {
  QueueInterposer::RegisterQueue(device_, queue_, &mutex_);
  g_have_fence_procs = false;
  EXPECT_EQ(Interposed()(queue_), VK_SUCCESS);
  EXPECT_EQ(g_idle.submit_calls, 0);
  EXPECT_EQ(g_idle.created, 0);
  EXPECT_EQ(g_idle.idle_calls, 1);
  EXPECT_TRUE(g_idle.idle_held);
}

TEST_F(QueueInterposerQueueIdle, AnUnregisteredQueuePassesThrough) {
  EXPECT_EQ(Interposed()(queue_), VK_SUCCESS);
  EXPECT_EQ(g_idle.idle_calls, 1);
  EXPECT_FALSE(g_idle.idle_held);
  EXPECT_EQ(g_idle.submit_calls, 0);
  EXPECT_EQ(g_idle.created, 0);
}

TEST_F(QueueInterposerQueueIdle, ThroughDeviceProcAddrToo) {
  QueueInterposer::RegisterQueue(device_, queue_, &mutex_);
  const auto gdpa =
      reinterpret_cast<PFN_vkGetDeviceProcAddr>(QueueInterposer::Interpose(
          VK_NULL_HANDLE, "vkGetDeviceProcAddr", FakeGipa));
  ASSERT_NE(gdpa, nullptr);
  const auto idle =
      reinterpret_cast<PFN_vkQueueWaitIdle>(gdpa(device_, "vkQueueWaitIdle"));
  ASSERT_NE(idle, nullptr);
  EXPECT_EQ(idle(queue_), VK_SUCCESS);
  EXPECT_EQ(g_idle.wait_calls, 1);
  EXPECT_FALSE(g_idle.wait_held);
}
