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

#pragma once

#include <sys/types.h>

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "security/security_config.h"

// Detects a ptrace tracer (strace, gdb, ...) attached to the shell (#1022).
//
// A tripwire, not protection: root can hide a tracer, patch this check, or
// attach and detach between two checks.  It catches the casual case and says
// so in the log; the platform image's ptrace policy (Yama, LSM) is what stops
// an attach.
namespace ihs::security {

// The TracerPid field of a /proc/<pid>/status text.  0 when nothing traces
// the process; nullopt when the field is missing or malformed.
std::optional<pid_t> ParseTracerPid(std::string_view status);

struct Tracer {
  pid_t pid = 0;
  std::string comm;  // empty when it cannot be read
  std::string exe;   // resolved path; empty when it cannot be read
};

// The tracer attached to any thread of this process, or nullopt when there
// is none (or /proc cannot be read).
std::optional<Tracer> CurrentTracer();

// Applies a SecurityConfig: denies attach when asked, checks at once, and
// then every tracer_check_interval_ms on a thread of its own, so the check
// does not depend on the watchdog or on a reactor that a tracer can stall.
class TracerMonitor {
 public:
  // @p allowed_exes are tracers to ignore, by resolved path: the crash
  // handler's crashpad_handler attaches to write a minidump, and acting on it
  // would lose the report.
  TracerMonitor(SecurityConfig config, std::vector<std::string> allowed_exes);
  ~TracerMonitor();

  TracerMonitor(const TracerMonitor&) = delete;
  TracerMonitor& operator=(const TracerMonitor&) = delete;

  // Checks once and applies the policy.  Returns true when a tracer that is
  // not allowed is attached (only reachable for kOff and kLog: kExit and
  // kAbort do not return).
  [[nodiscard]] bool CheckNow() const;

 private:
  [[nodiscard]] bool IsAllowed(const Tracer& tracer) const;
  void Run();

  const SecurityConfig config_;
  const std::vector<std::string> allowed_exes_;

  std::mutex mutex_;
  std::condition_variable cv_;
  bool stop_ = false;
  std::thread thread_;
};

// The crash handler's crashpad_handler, by resolved path, when the build has
// one; empty otherwise.
std::vector<std::string> CrashHandlerExes();

}  // namespace ihs::security
