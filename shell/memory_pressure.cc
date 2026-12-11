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

#include "memory_pressure.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cstring>
#include <fstream>
#include <sstream>
#include <utility>

#include "logging/logging.h"

namespace homescreen {

std::optional<MemoryPressureMode> ParseMemoryPressureMode(
    const std::string_view s) {
  if (s == "off") {
    return MemoryPressureMode::kOff;
  }
  if (s == "auto") {
    return MemoryPressureMode::kAuto;
  }
  if (s == "psi") {
    return MemoryPressureMode::kPsi;
  }
  if (s == "meminfo") {
    return MemoryPressureMode::kMeminfo;
  }
  return std::nullopt;
}

const char* ToString(const MemoryPressureMode mode) {
  switch (mode) {
    case MemoryPressureMode::kOff:
      return "off";
    case MemoryPressureMode::kAuto:
      return "auto";
    case MemoryPressureMode::kPsi:
      return "psi";
    case MemoryPressureMode::kMeminfo:
      return "meminfo";
  }
  return "off";
}

MemoryPressureConfig MemoryPressureConfigFrom(
    const std::optional<std::string>& mode,
    const std::optional<int64_t> stall_ms,
    const std::optional<int64_t> window_ms,
    const std::optional<int64_t> available_percent,
    std::vector<std::string>* errors) {
  MemoryPressureConfig c;
  const auto bad = [errors](std::string e) {
    if (errors != nullptr) {
      errors->push_back(std::move(e));
    }
  };
  if (mode.has_value()) {
    if (const auto m = ParseMemoryPressureMode(*mode)) {
      c.mode = *m;
    } else {
      bad("memory_pressure '" + *mode +
          "' is not off, auto, psi or meminfo; notices stay off");
    }
  }
  if (window_ms.has_value()) {
    if (*window_ms >= 500 && *window_ms <= 10000) {
      c.window_ms = static_cast<uint32_t>(*window_ms);
    } else {
      bad("memory_pressure_window_ms " + std::to_string(*window_ms) +
          " is not within 500..10000; using " + std::to_string(c.window_ms));
    }
  }
  if (stall_ms.has_value()) {
    if (*stall_ms >= 1 && *stall_ms <= c.window_ms) {
      c.stall_ms = static_cast<uint32_t>(*stall_ms);
    } else {
      bad("memory_pressure_stall_ms " + std::to_string(*stall_ms) +
          " is not within 1.." + std::to_string(c.window_ms) + "; using " +
          std::to_string(c.stall_ms));
    }
  }
  if (c.stall_ms > c.window_ms) {
    c.stall_ms = c.window_ms;
  }
  if (available_percent.has_value()) {
    if (*available_percent >= 1 && *available_percent <= 50) {
      c.available_percent = static_cast<uint32_t>(*available_percent);
    } else {
      bad("memory_pressure_available_percent " +
          std::to_string(*available_percent) + " is not within 1..50; using " +
          std::to_string(c.available_percent));
    }
  }
  if (c.mode == MemoryPressureMode::kOff &&
      (stall_ms.has_value() || window_ms.has_value() ||
       available_percent.has_value())) {
    bad("memory_pressure_* tuning is set but memory_pressure is off; set "
        "memory_pressure = \"auto\" to use it");
  }
  return c;
}

std::string PsiTrigger(const uint32_t stall_ms, const uint32_t window_ms) {
  return "some " + std::to_string(uint64_t{stall_ms} * 1000) + " " +
         std::to_string(uint64_t{window_ms} * 1000);
}

std::optional<MemInfo> ParseMemInfo(const std::string_view text) {
  std::optional<uint64_t> total;
  std::optional<uint64_t> available;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t end = text.find('\n', pos);
    if (end == std::string_view::npos) {
      end = text.size();
    }
    const std::string_view line = text.substr(pos, end - pos);
    pos = end + 1;
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) {
      continue;
    }
    const std::string_view key = line.substr(0, colon);
    std::optional<uint64_t>* out = key == "MemTotal"       ? &total
                                   : key == "MemAvailable" ? &available
                                                           : nullptr;
    if (out == nullptr) {
      continue;
    }
    std::string_view v = line.substr(colon + 1);
    while (!v.empty() && v.front() == ' ') {
      v.remove_prefix(1);
    }
    uint64_t n = 0;
    const auto [p, ec] = std::from_chars(v.data(), v.data() + v.size(), n);
    if (ec == std::errc() && p != v.data()) {
      *out = n;
    }
  }
  if (!total.has_value() || !available.has_value() || *total == 0) {
    return std::nullopt;
  }
  return MemInfo{*total, *available};
}

bool LowMemoryLatch::Update(const MemInfo& m) {
  if (m.total_kb == 0) {
    return false;
  }
  // In hundredths of a percent, so a 1 % threshold on a small board is not
  // rounded away.
  const uint64_t avail = m.available_kb * 10000 / m.total_kb;
  const uint64_t below = uint64_t{threshold_} * 100;
  const uint64_t above = uint64_t{threshold_ + kRearmPercent} * 100;
  if (!low_ && avail < below) {
    low_ = true;
    return true;
  }
  if (low_ && avail >= above) {
    low_ = false;
  }
  return false;
}

bool PressureEpisode::Event(const std::chrono::steady_clock::time_point now) {
  const bool starts = !last_.has_value() || now - *last_ >= kQuiet;
  last_ = now;
  return starts;
}

MemoryPressureMonitor::MemoryPressureMonitor(
    asio::io_context& ioc,
    MemoryPressureConfig config,
    std::function<void(const std::string&)> notify,
    std::string proc)
    : ioc_(ioc),
      config_(config),
      notify_(std::move(notify)),
      proc_(std::move(proc)),
      latch_(config.available_percent) {}

MemoryPressureMonitor::~MemoryPressureMonitor() {
  Stop();
}

MemoryPressureMode MemoryPressureMonitor::Start() {
  switch (config_.mode) {
    case MemoryPressureMode::kOff:
      ihs::log::debug("[memory] pressure notices off");
      return MemoryPressureMode::kOff;
    case MemoryPressureMode::kPsi:
      if (!StartPsi()) {
        ihs::log::error(
            "[memory] memory_pressure = psi, but the kernel took no trigger on "
            "{}/pressure/memory; no pressure notices. Use auto to fall back "
            "to MemAvailable",
            proc_);
        return MemoryPressureMode::kOff;
      }
      return MemoryPressureMode::kPsi;
    case MemoryPressureMode::kAuto:
      if (StartPsi()) {
        return MemoryPressureMode::kPsi;
      }
      [[fallthrough]];
    case MemoryPressureMode::kMeminfo:
      if (!ParseMemInfo([this] {
             std::ifstream in(proc_ + "/meminfo");
             std::stringstream ss;
             ss << in.rdbuf();
             return ss.str();
           }())
               .has_value()) {
        ihs::log::warn(
            "[memory] {}/meminfo has no MemTotal and MemAvailable; no "
            "pressure notices",
            proc_);
        return MemoryPressureMode::kOff;
      }
      timer_ = std::make_unique<asio::steady_timer>(ioc_);
      ihs::log::info(
          "[memory] pressure notices from MemAvailable below {}% of MemTotal, "
          "read every {} s",
          config_.available_percent, kMeminfoPeriod.count());
      ArmMeminfo();
      return MemoryPressureMode::kMeminfo;
  }
  return MemoryPressureMode::kOff;
}

bool MemoryPressureMonitor::StartPsi() {
  const std::string path = proc_ + "/pressure/memory";
  const int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    ihs::log::debug("[memory] open {}: {}", path, std::strerror(errno));
    return false;
  }
  const std::string trigger = PsiTrigger(config_.stall_ms, config_.window_ms);
  // The kernel wants the terminating NUL too.
  if (::write(fd, trigger.c_str(), trigger.size() + 1) < 0) {
    const int err = errno;
    ::close(fd);
    ihs::log::info(
        "[memory] {} refused trigger '{}': {}{}", path, trigger,
        std::strerror(err),
        err == EINVAL || err == EPERM
            ? " (an unprivileged process needs a window that is a multiple "
              "of 2000 ms)"
            : "");
    return false;
  }
  psi_ = std::make_unique<asio::posix::stream_descriptor>(ioc_, fd);
  ihs::log::info(
      "[memory] pressure notices from PSI: {} ms of stall within {} ms",
      config_.stall_ms, config_.window_ms);
  ArmPsi();
  return true;
}

void MemoryPressureMonitor::ArmPsi() {
  // POLLPRI is what the kernel raises for a trigger, and what wait_error
  // waits for.
  psi_->async_wait(
      asio::posix::stream_descriptor::wait_error,
      [this, alive = std::weak_ptr<bool>(alive_)](const std::error_code& ec) {
        if (ec || alive.expired()) {
          return;
        }
        if (episode_.Event(std::chrono::steady_clock::now())) {
          notify_("PSI: " + std::to_string(config_.stall_ms) +
                  " ms of memory stall within " +
                  std::to_string(config_.window_ms) + " ms");
        }
        ArmPsi();
      });
}

void MemoryPressureMonitor::ArmMeminfo() {
  timer_->expires_after(kMeminfoPeriod);
  timer_->async_wait(
      [this, alive = std::weak_ptr<bool>(alive_)](const std::error_code& ec) {
        if (ec || alive.expired()) {
          return;
        }
        ReadMeminfo();
        ArmMeminfo();
      });
}

void MemoryPressureMonitor::ReadMeminfo() {
  std::ifstream in(proc_ + "/meminfo");
  std::stringstream ss;
  ss << in.rdbuf();
  const auto m = ParseMemInfo(ss.str());
  if (m.has_value() && latch_.Update(*m)) {
    notify_("MemAvailable " + std::to_string(m->available_kb / 1024) +
            " MiB of " + std::to_string(m->total_kb / 1024) + " MiB, below " +
            std::to_string(config_.available_percent) + "%");
  }
}

void MemoryPressureMonitor::Stop() {
  alive_ = std::make_shared<bool>(true);  // orphans queued completions
  std::error_code ec;
  if (psi_) {
    psi_->cancel(ec);
    psi_->close(ec);
    psi_.reset();
  }
  if (timer_) {
    timer_->cancel();
    timer_.reset();
  }
}

}  // namespace homescreen
