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

// Tells the engines when the system runs low on memory (#992), so a Flutter
// app drops its image caches and the engine its GPU resource caches before the
// kernel's OOM killer has to act: FlutterEngineNotifyLowMemoryWarning, which
// also sends {"type": "memoryPressure"} on flutter/system.
//
// Two sources:
//   psi     - a pressure stall trigger on /proc/pressure/memory: woken when
//             tasks stalled on memory for stall_ms within a window_ms window.
//             The kernel lets an unprivileged process set one only with a
//             window that is a multiple of 2 s.
//   meminfo - MemAvailable in /proc/meminfo, read every 2 s, against a
//             percentage of MemTotal. For kernels without PSI (CONFIG_PSI off,
//             or psi=0 on the command line).
// auto uses psi where the kernel takes the trigger, else meminfo. Off unless
// [global] memory_pressure names a source.
//
// One notice per episode: an episode ends after kQuiet with no further
// pressure (psi), or once MemAvailable is back above the threshold by
// kRearmPercent (meminfo).

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "asio/io_context.hpp"
#include "asio/posix/stream_descriptor.hpp"
#include "asio/steady_timer.hpp"

namespace homescreen {

enum class MemoryPressureMode { kOff, kAuto, kPsi, kMeminfo };

struct MemoryPressureConfig {
  MemoryPressureMode mode = MemoryPressureMode::kOff;
  uint32_t stall_ms = 150;
  uint32_t window_ms = 2000;
  uint32_t available_percent = 5;
};

// The config from [global]'s memory_pressure keys. A value out of range is
// reported in @p errors and the default kept: a bad value must not stop the
// shell. A tuning key set while the mode is off is reported too, since it
// does nothing.
//   mode              off | auto | psi | meminfo
//   stall_ms          1 .. window_ms
//   window_ms         500 .. 10000 (the kernel's bounds)
//   available_percent 1 .. 50
MemoryPressureConfig MemoryPressureConfigFrom(
    const std::optional<std::string>& mode,
    std::optional<int64_t> stall_ms,
    std::optional<int64_t> window_ms,
    std::optional<int64_t> available_percent,
    std::vector<std::string>* errors);

// "off" | "auto" | "psi" | "meminfo".
std::optional<MemoryPressureMode> ParseMemoryPressureMode(std::string_view s);
const char* ToString(MemoryPressureMode mode);

// The trigger written to /proc/pressure/memory: "some <us> <us>".
std::string PsiTrigger(uint32_t stall_ms, uint32_t window_ms);

struct MemInfo {
  uint64_t total_kb = 0;
  uint64_t available_kb = 0;
};
// MemTotal and MemAvailable from /proc/meminfo's text; none without both.
std::optional<MemInfo> ParseMemInfo(std::string_view text);

// The meminfo source's episode: fires once when available drops below the
// threshold, and again only after it has been back above it by kRearmPercent.
class LowMemoryLatch {
 public:
  static constexpr uint32_t kRearmPercent = 2;
  explicit LowMemoryLatch(uint32_t threshold_percent)
      : threshold_(threshold_percent) {}
  // True when this reading starts an episode.
  bool Update(const MemInfo& m);

 private:
  uint32_t threshold_;
  bool low_ = false;
};

// The psi source's episode: fires on an event after kQuiet without one.
class PressureEpisode {
 public:
  static constexpr std::chrono::seconds kQuiet{10};
  bool Event(std::chrono::steady_clock::time_point now);

 private:
  std::optional<std::chrono::steady_clock::time_point> last_;
};

class MemoryPressureMonitor {
 public:
  // @p notify runs on @p ioc's thread, once per episode, with what was seen.
  // @p proc is /proc, for tests.
  MemoryPressureMonitor(asio::io_context& ioc,
                        MemoryPressureConfig config,
                        std::function<void(const std::string& why)> notify,
                        std::string proc = "/proc");
  ~MemoryPressureMonitor();
  MemoryPressureMonitor(const MemoryPressureMonitor&) = delete;
  MemoryPressureMonitor& operator=(const MemoryPressureMonitor&) = delete;

  // Starts watching; the source it uses, or kOff when it watches nothing.
  MemoryPressureMode Start();
  void Stop();

  static constexpr std::chrono::seconds kMeminfoPeriod{2};

 private:
  bool StartPsi();
  void ArmPsi();
  void ArmMeminfo();
  void ReadMeminfo();

  asio::io_context& ioc_;
  MemoryPressureConfig config_;
  std::function<void(const std::string&)> notify_;
  std::string proc_;
  std::unique_ptr<asio::posix::stream_descriptor> psi_;
  std::unique_ptr<asio::steady_timer> timer_;
  PressureEpisode episode_;
  LowMemoryLatch latch_;
  // Cleared by Stop, so a completion already queued does nothing.
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

}  // namespace homescreen
