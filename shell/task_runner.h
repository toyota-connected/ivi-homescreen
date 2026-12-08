/*
 * Copyright 2023 Toyota Connected North America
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

#include <future>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "asio/executor_work_guard.hpp"
#include "asio/io_context.hpp"
#include "asio/io_context_strand.hpp"
#include "asio/post.hpp"

#include "flutter/shell/platform/embedder/embedder.h"

#include "config/common.h"
#include "handler_priority_queue.h"

class TaskRunner {
 public:
  explicit TaskRunner(std::string name, FlutterEngine& engine);

  ~TaskRunner();

  static pthread_t GetThreadId() { return pthread_self(); };

  /// The pthread this runner's thread is running on, for
  /// pthread_setaffinity_np. Distinct from GetThreadId(), which answers for the
  /// *calling* thread and so cannot be used to pin someone else's.
  [[nodiscard]] pthread_t NativeHandle() const { return pthread_self_; }

  [[nodiscard]] bool IsThreadEqual(const pthread_t threadid) const {
    return pthread_equal(threadid, pthread_self_) != 0;
  };

  void QueueFlutterTask(size_t index,
                        uint64_t target_time,
                        FlutterTask task,
                        void* context);

  std::future<FlutterEngineResult> QueuePlatformMessage(
      const char* channel,
      std::unique_ptr<std::vector<uint8_t>> message,
      FlutterPlatformMessageResponseHandle* handle = nullptr) const;

  [[nodiscard]] std::future<FlutterEngineResult> QueueUpdateLocales(
      std::vector<const FlutterLocale*> locales) const;

  /// Runs `fn` on this runner's thread and returns its result: inline when
  /// called there, otherwise posted and waited for.  The engine expects most
  /// of its API on the platform thread (#959).  A caller holding a lock that
  /// a task on this thread takes must use Post instead.
  template <typename F>
  std::invoke_result_t<F> RunSync(F&& fn) {
    if (IsThreadEqual(pthread_self())) {
      return std::forward<F>(fn)();
    }
    std::packaged_task<std::invoke_result_t<F>()> task(std::forward<F>(fn));
    auto result = task.get_future();
    asio::post(*strand_, [&task]() { task(); });
    return result.get();
  }

  /// Runs `fn` on this runner's thread without waiting for it: inline when
  /// called there, otherwise queued behind what was posted before.  `fn` must
  /// own everything it uses.
  template <typename F>
  void Post(F&& fn) {
    if (IsThreadEqual(pthread_self())) {
      std::forward<F>(fn)();
      return;
    }
    asio::post(*strand_, std::forward<F>(fn));
  }

  std::string GetName() { return name_; }

  [[nodiscard]] asio::io_context::strand* GetStrandContext() const {
    return strand_.get();
  }

  // Raw io_context for callers that need to construct asio I/O objects
  // (e.g. posix::stream_descriptor) bound to this runner's executor.
  // The single worker thread inside TaskRunner drives the context, so
  // any async completion handler armed against it runs on the same
  // thread that processes Flutter tasks — useful for callbacks that
  // must run on the FlutterEngineRun thread.
  [[nodiscard]] asio::io_context* GetIoContext() const {
    return io_context_.get();
  }

 private:
  std::string name_;
  FlutterEngine& engine_;
  std::thread thread_;
  pthread_t pthread_self_;
  std::unique_ptr<asio::io_context> io_context_;
  asio::executor_work_guard<decltype(io_context_->get_executor())> work_;
  std::unique_ptr<asio::io_context::strand> strand_;
  std::unique_ptr<handler_priority_queue> pri_queue_;
};
