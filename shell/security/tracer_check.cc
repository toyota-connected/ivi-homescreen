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

#include "security/tracer_check.h"

#include <sys/prctl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

#include <config/common.h>

#include "logging/logger.hpp"
#include "logging/logging.h"

namespace ihs::security {

namespace {

std::string ReadFile(const std::string& path) {
  std::ifstream in(path);
  if (!in) {
    return {};
  }
  std::ostringstream out;
  out << in.rdbuf();
  return out.str();
}

std::string ReadComm(const pid_t pid) {
  std::string comm = ReadFile("/proc/" + std::to_string(pid) + "/comm");
  while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r')) {
    comm.pop_back();
  }
  return comm;
}

std::string ReadExe(const pid_t pid) {
  std::error_code ec;
  auto exe = std::filesystem::read_symlink(
      "/proc/" + std::to_string(pid) + "/exe", ec);
  return ec ? std::string() : exe.string();
}

}  // namespace

std::optional<pid_t> ParseTracerPid(const std::string_view status) {
  constexpr std::string_view kField = "TracerPid:";
  size_t pos = 0;
  while (pos < status.size()) {
    const size_t eol = std::min(status.find('\n', pos), status.size());
    const std::string_view line = status.substr(pos, eol - pos);
    pos = eol + 1;
    if (line.substr(0, kField.size()) != kField) {
      continue;
    }
    std::string_view value = line.substr(kField.size());
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
      value.remove_prefix(1);
    }
    if (value.empty() || value.size() > 10) {
      return std::nullopt;
    }
    int64_t pid = 0;
    for (const char c : value) {
      if (c < '0' || c > '9') {
        return std::nullopt;
      }
      pid = pid * 10 + (c - '0');
    }
    if (pid > INT32_MAX) {
      return std::nullopt;
    }
    return static_cast<pid_t>(pid);
  }
  return std::nullopt;
}

std::optional<Tracer> CurrentTracer() {
  // Every thread, not just the leader: ptrace attaches to one thread at a
  // time, and /proc/self/status only shows the leader's tracer.  Fall back to
  // that file when the task directory cannot be listed.
  std::vector<std::string> status_files;
  std::error_code ec;
  for (std::filesystem::directory_iterator it("/proc/self/task", ec), end;
       !ec && it != end; it.increment(ec)) {
    status_files.push_back((it->path() / "status").string());
  }
  if (status_files.empty()) {
    status_files.emplace_back("/proc/self/status");
  }
  for (const auto& file : status_files) {
    const auto pid = ParseTracerPid(ReadFile(file));
    if (pid && *pid != 0) {
      return Tracer{*pid, ReadComm(*pid), ReadExe(*pid)};
    }
  }
  return std::nullopt;
}

std::vector<std::string> CrashHandlerExes() {
  std::vector<std::string> exes;
#if BUILD_CRASH_HANDLER
  // Where CrashHandler points sentry, and where sentry looks when that is
  // missing: next to the executable.
  std::vector<std::filesystem::path> candidates{kCrashpadBinaryPath};
  std::error_code ec;
  if (const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
      !ec) {
    candidates.push_back(self.parent_path() / "crashpad_handler");
  }
  for (const auto& candidate : candidates) {
    std::error_code canon_ec;
    const auto path = std::filesystem::canonical(candidate, canon_ec);
    if (!canon_ec &&
        std::find(exes.begin(), exes.end(), path.string()) == exes.end()) {
      exes.push_back(path.string());
    }
  }
#endif
  return exes;
}

TracerMonitor::TracerMonitor(SecurityConfig config,
                             std::vector<std::string> allowed_exes)
    : config_(std::move(config)), allowed_exes_(std::move(allowed_exes)) {
  if (config_.deny_attach) {
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) == 0) {
      ihs::log::info("[security] deny_attach: the process is not dumpable");
    } else {
      ihs::log::error("[security] deny_attach: prctl failed: {}",
                      std::strerror(errno));
    }
  }
  if (config_.tracer_policy == Policy::kOff) {
    return;
  }
  ihs::log::info("[security] tracer check: policy {}, interval {} ms",
                 PolicyName(config_.tracer_policy),
                 config_.tracer_check_interval_ms);
  (void)CheckNow();
  if (config_.tracer_check_interval_ms > 0) {
    thread_ = std::thread([this] { Run(); });
  }
}

TracerMonitor::~TracerMonitor() {
  {
    std::scoped_lock lock(mutex_);
    stop_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) {
    thread_.join();
  }
}

bool TracerMonitor::IsAllowed(const Tracer& tracer) const {
  return !tracer.exe.empty() &&
         std::find(allowed_exes_.begin(), allowed_exes_.end(), tracer.exe) !=
             allowed_exes_.end();
}

bool TracerMonitor::CheckNow() const {
  if (config_.tracer_policy == Policy::kOff) {
    return false;
  }
  const auto tracer = CurrentTracer();
  if (!tracer || IsAllowed(*tracer)) {
    return false;
  }
  const std::string comm = tracer->comm.empty() ? "?" : tracer->comm;
  const std::string exe = tracer->exe.empty() ? "?" : tracer->exe;
  return Enforce(config_.tracer_policy,
                 {"traced by pid " + std::to_string(tracer->pid) + " (" + comm +
                  ", " + exe + ")"});
}

void TracerMonitor::Run() {
  const auto interval =
      std::chrono::milliseconds(config_.tracer_check_interval_ms);
  // Under kLog, report a tracer once rather than every interval; report again
  // when it goes and another comes.
  bool reported = false;
  std::unique_lock lock(mutex_);
  while (!cv_.wait_for(lock, interval, [this] { return stop_; })) {
    lock.unlock();
    if (config_.tracer_policy == Policy::kLog && reported) {
      reported = CurrentTracer().has_value();
    } else {
      reported = CheckNow();
    }
    lock.lock();
  }
}

}  // namespace ihs::security
