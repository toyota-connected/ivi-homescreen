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

#include "security/security_config.h"

#include <cstdlib>
#include <filesystem>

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

// Reads a policy key; a bad value is logged and leaves @p out as it was.
void ReadPolicy(const toml::table& security,
                const std::string_view key,
                Policy& out) {
  const auto* text = security.get_as<std::string>(key);
  if (text == nullptr) {
    return;
  }
  if (const auto parsed = ParsePolicy(text->get())) {
    out = *parsed;
  } else {
    ihs::log::error(
        "[security] {} '{}' is not one of off, log, exit, abort; leaving it {}",
        key, text->get(), PolicyName(out));
  }
}

}  // namespace

std::optional<Policy> ParsePolicy(const std::string_view text) {
  if (text == "off") {
    return Policy::kOff;
  }
  if (text == "log") {
    return Policy::kLog;
  }
  if (text == "exit") {
    return Policy::kExit;
  }
  if (text == "abort") {
    return Policy::kAbort;
  }
  return std::nullopt;
}

const char* PolicyName(const Policy policy) {
  switch (policy) {
    case Policy::kOff:
      return "off";
    case Policy::kLog:
      return "log";
    case Policy::kExit:
      return "exit";
    case Policy::kAbort:
      return "abort";
  }
  return "?";
}

bool Enforce(const Policy policy, const std::vector<std::string>& findings) {
  if (findings.empty() || policy == Policy::kOff) {
    return false;
  }
  if (policy == Policy::kLog) {
    for (const auto& finding : findings) {
      ihs::log::error("[security] {}", finding);
    }
    return true;
  }
  // critical flushes the log before we go.
  for (const auto& finding : findings) {
    ihs::log::critical("[security] {}", finding);
  }
  if (policy == Policy::kExit) {
    ihs::log::critical("[security] exiting");
    std::_Exit(EXIT_FAILURE);
  }
  ihs::log::critical("[security] aborting");
  std::abort();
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

  ReadPolicy(*security, "tracer_policy", config.tracer_policy);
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
  ReadPolicy(*security, "preload_policy", config.preload_policy);
  if (const auto* dirs =
          security->get_as<toml::array>("preload_trusted_dirs")) {
    for (const auto& dir : *dirs) {
      const auto path = dir.value<std::string>();
      if (path && !path->empty() && path->front() == '/') {
        config.preload_trusted_dirs.push_back(*path);
      } else {
        ihs::log::error(
            "[security] preload_trusted_dirs: skipping an entry that is not "
            "an absolute path");
      }
    }
  }
  return config;
}

}  // namespace ihs::security
