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

#define TOML_EXCEPTIONS 0
#include <tomlplusplus/toml.hpp>

#include "logging/logger.hpp"
#include "logging/logging.h"

namespace ihs::security {

namespace {

// Bounds for tracer_check_interval_ms when it is not 0.  The floor keeps a
// typo from turning the check into a busy loop; the ceiling is an hour.
constexpr int64_t kMinIntervalMs = 100;
constexpr int64_t kMaxIntervalMs = 3600 * 1000;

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

std::optional<TracerPolicy> ParseTracerPolicy(const std::string_view text) {
  if (text == "off") {
    return TracerPolicy::kOff;
  }
  if (text == "log") {
    return TracerPolicy::kLog;
  }
  if (text == "exit") {
    return TracerPolicy::kExit;
  }
  if (text == "abort") {
    return TracerPolicy::kAbort;
  }
  return std::nullopt;
}

const char* TracerPolicyName(const TracerPolicy policy) {
  switch (policy) {
    case TracerPolicy::kOff:
      return "off";
    case TracerPolicy::kLog:
      return "log";
    case TracerPolicy::kExit:
      return "exit";
    case TracerPolicy::kAbort:
      return "abort";
  }
  return "?";
}

SecurityConfig LoadSecurityConfig(const std::string& config_path) {
  SecurityConfig config;
  if (config_path.empty()) {
    return config;
  }
  std::error_code ec;
  if (!std::filesystem::exists(config_path, ec)) {
    return config;
  }
  auto result = toml::parse_file(config_path);
  if (!result) {
    ihs::log::error("[security] {}: {}", config_path,
                    result.error().description());
    return config;
  }
  const auto* security = result.table().get_as<toml::table>("security");
  if (security == nullptr) {
    return config;
  }

  if (const auto* policy = security->get_as<std::string>("tracer_policy")) {
    if (const auto parsed = ParseTracerPolicy(policy->get())) {
      config.tracer_policy = *parsed;
    } else {
      ihs::log::error(
          "[security] tracer_policy '{}' is not one of off, log, exit, abort; "
          "leaving it off",
          policy->get());
    }
  }
  if (const auto* interval =
          security->get_as<int64_t>("tracer_check_interval_ms")) {
    const int64_t ms = interval->get();
    if (ms == 0 || (ms >= kMinIntervalMs && ms <= kMaxIntervalMs)) {
      config.tracer_check_interval_ms = static_cast<uint32_t>(ms);
    } else {
      ihs::log::error(
          "[security] tracer_check_interval_ms {} is outside 0 or {}..{}; "
          "checking at startup only",
          ms, kMinIntervalMs, kMaxIntervalMs);
    }
  }
  if (const auto* deny = security->get_as<bool>("deny_attach")) {
    config.deny_attach = deny->get();
  }
  return config;
}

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
    : config_(config), allowed_exes_(std::move(allowed_exes)) {
  if (config_.deny_attach) {
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) == 0) {
      ihs::log::info("[security] deny_attach: the process is not dumpable");
    } else {
      ihs::log::error("[security] deny_attach: prctl failed: {}",
                      std::strerror(errno));
    }
  }
  if (config_.tracer_policy == TracerPolicy::kOff) {
    return;
  }
  ihs::log::info("[security] tracer check: policy {}, interval {} ms",
                 TracerPolicyName(config_.tracer_policy),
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
  if (config_.tracer_policy == TracerPolicy::kOff) {
    return false;
  }
  const auto tracer = CurrentTracer();
  if (!tracer || IsAllowed(*tracer)) {
    return false;
  }
  const std::string comm = tracer->comm.empty() ? "?" : tracer->comm;
  const std::string exe = tracer->exe.empty() ? "?" : tracer->exe;
  switch (config_.tracer_policy) {
    case TracerPolicy::kOff:
      return false;
    case TracerPolicy::kLog:
      ihs::log::error("[security] traced by pid {} ({}, {})", tracer->pid, comm,
                      exe);
      return true;
    case TracerPolicy::kExit:
      // critical flushes the log before we go.
      ihs::log::critical("[security] traced by pid {} ({}, {}); exiting",
                         tracer->pid, comm, exe);
      std::_Exit(EXIT_FAILURE);
    case TracerPolicy::kAbort:
      ihs::log::critical("[security] traced by pid {} ({}, {}); aborting",
                         tracer->pid, comm, exe);
      std::abort();
  }
  return true;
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
    if (config_.tracer_policy == TracerPolicy::kLog && reported) {
      reported = CurrentTracer().has_value();
    } else {
      reported = CheckNow();
    }
    lock.lock();
  }
}

}  // namespace ihs::security
