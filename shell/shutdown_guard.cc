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

#include "shutdown_guard.h"

#include <atomic>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <system_error>
#include <thread>

#include <sys/eventfd.h>
#include <unistd.h>

#include "logging/logging.h"

namespace shutdown_guard {
namespace {

// Written by Arm(), from a signal handler too. Never closed: the thread reads
// it for as long as the process lives.
std::atomic<int> g_arm_fd{-1};
std::atomic<bool> g_teardown_done{false};

constexpr std::chrono::milliseconds kMaxLimit{3'600'000};

// How long the last steps may take before the kernel ends the process.
constexpr unsigned kLastStepsSeconds = 2;

void ArmLastResortAlarm() {
  // The logger or a quick_exit handler could wait for a lock that a stuck
  // thread holds. SIGALRM's default action does not wait for anything.
  std::signal(SIGALRM, SIG_DFL);
  sigset_t alarm_only;
  sigemptyset(&alarm_only);
  sigaddset(&alarm_only, SIGALRM);
  pthread_sigmask(SIG_UNBLOCK, &alarm_only, nullptr);
  alarm(kLastStepsSeconds);
}

[[noreturn]] void Leave(const std::chrono::milliseconds limit) {
  ArmLastResortAlarm();

  // Straight to stderr first, which needs no lock.
  constexpr std::string_view kMessage =
      "homescreen: shutdown did not finish in time, leaving\n";
  const ssize_t n = write(STDERR_FILENO, kMessage.data(), kMessage.size());
  (void)n;

  if (g_teardown_done.load(std::memory_order_acquire)) {
    _exit(EXIT_FAILURE);
  }
  ihs::log::error(
      "Shutdown did not finish within {} ms: a thread is stuck, most likely in "
      "a graphics driver or a plugin. Leaving without the rest of the teardown "
      "(IVI_SHUTDOWN_TIMEOUT_MS sets the limit, 0 removes it).",
      limit.count());
  // Sinks may write from a thread of their own.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  std::quick_exit(EXIT_FAILURE);
}

[[noreturn]] void Run(const int fd, const std::chrono::milliseconds limit) {
  uint64_t count = 0;
  while (read(fd, &count, sizeof(count)) !=
         static_cast<ssize_t>(sizeof(count))) {
    if (errno != EINTR) {
      // Cannot happen with a blocking eventfd. Do not end a healthy process.
      for (;;) {
        pause();
      }
    }
  }
  std::this_thread::sleep_for(limit);
  Leave(limit);
}

}  // namespace

[[noreturn]] void ExitOnFlipStall() {
  // The compositor destructor waits on the same flip. Skip it, but still
  // run quick-exit handlers to restore the console keyboard mode.
  ArmLastResortAlarm();
  constexpr std::string_view message =
      "homescreen: GPU flip stalled, exiting without releasing scanout "
      "buffers\n";
  const ssize_t n = write(STDERR_FILENO, message.data(), message.size());
  (void)n;
  std::quick_exit(EXIT_FAILURE);
}

std::chrono::milliseconds LimitFromEnv() {
  const char* text = std::getenv("IVI_SHUTDOWN_TIMEOUT_MS");
  if (text == nullptr || *text == '\0') {
    return kDefaultLimit;
  }
  const std::string_view value(text);
  int64_t ms = 0;
  const auto [end, error] =
      std::from_chars(value.data(), value.data() + value.size(), ms);
  if (error != std::errc{} || end != value.data() + value.size() || ms < 0 ||
      ms > kMaxLimit.count()) {
    ihs::log::warn(
        "IVI_SHUTDOWN_TIMEOUT_MS='{}' is not a number from 0 to {}; using {}",
        value, kMaxLimit.count(), kDefaultLimit.count());
    return kDefaultLimit;
  }
  return std::chrono::milliseconds(ms);
}

void Start(const std::chrono::milliseconds limit) {
  if (limit <= std::chrono::milliseconds::zero() ||
      g_arm_fd.load(std::memory_order_acquire) >= 0) {
    return;
  }
  // Blocking, so the thread can sleep in read().
  const int fd = eventfd(0, EFD_CLOEXEC);
  if (fd < 0) {
    ihs::log::warn("No limit on shutdown: eventfd failed: {}",
                   std::strerror(errno));
    return;
  }
  // The thread inherits a full signal mask, so signals keep going to the
  // threads that expect them.
  sigset_t all;
  sigset_t before;
  sigfillset(&all);
  pthread_sigmask(SIG_SETMASK, &all, &before);
  try {
    // Detached: it lasts as long as the process, exit handlers included.
    std::thread(&Run, fd, limit).detach();
    g_arm_fd.store(fd, std::memory_order_release);
  } catch (const std::system_error& e) {
    ihs::log::warn("No limit on shutdown: no thread: {}", e.what());
    close(fd);
  }
  pthread_sigmask(SIG_SETMASK, &before, nullptr);
}

void Arm() {
  const int fd = g_arm_fd.load(std::memory_order_acquire);
  if (fd < 0) {
    return;
  }
  // A signal handler must leave errno as it found it.
  const int saved = errno;
  const uint64_t one = 1;
  const ssize_t n = write(fd, &one, sizeof(one));
  (void)n;
  errno = saved;
}

void TeardownDone() {
  g_teardown_done.store(true, std::memory_order_release);
}

}  // namespace shutdown_guard
