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

#include <sys/stat.h>

#include <cstdlib>
#include <filesystem>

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

// Reads a policy key.  A bad value, or one weaker than @p floor, is logged
// and leaves @p out at the floor.
template <typename P>
void ReadPolicy(const toml::table& security,
                const std::string_view key,
                std::optional<P> (*parse)(std::string_view),
                const char* (*name)(P),
                const char* choices,
                const P floor,
                P& out) {
  const auto* text = security.get_as<std::string>(key);
  if (text == nullptr) {
    return;
  }
  const auto parsed = parse(text->get());
  if (!parsed) {
    ihs::log::error("[security] {} '{}' is not one of {}; keeping {}", key,
                    text->get(), choices, name(out));
    return;
  }
  if (Stricter(*parsed, floor) != *parsed) {
    ihs::log::warn("[security] {} '{}' is below this build's floor; keeping {}",
                   key, text->get(), name(floor));
    return;
  }
  out = *parsed;
}

void ReadPolicy(const toml::table& security,
                const std::string_view key,
                const Policy floor,
                Policy& out) {
  ReadPolicy<Policy>(security, key, ParsePolicy, PolicyName,
                     "off, log, exit, abort", floor, out);
}

bool IsRootOnlyPath(const std::string& path) {
  struct stat st{};
  return stat(path.c_str(), &st) == 0 && IsRootOnly(st.st_uid, st.st_mode);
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

Policy Stricter(const Policy a, const Policy b) {
  return static_cast<int>(a) >= static_cast<int>(b) ? a : b;
}

SecurityConfig BuildFloor() {
  SecurityConfig floor;
#if BUILD_SECURITY_HARDENING
  floor.tracer_policy =
      ParsePolicy(kSecurityTracerPolicyFloor).value_or(Policy::kOff);
  floor.preload_policy =
      ParsePolicy(kSecurityPreloadPolicyFloor).value_or(Policy::kOff);
  floor.tracer_check_interval_ms = kSecurityTracerIntervalFloorMs;
  floor.cache_policy =
      ParseCachePolicy(kSecurityCachePolicyFloor).value_or(CachePolicy::kOff);
#endif
  floor.deny_attach = SECURITY_DENY_ATTACH != 0;
  return floor;
}

bool IsRootOnly(const uid_t uid, const mode_t mode) {
  return uid == 0 && (mode & (S_IWGRP | S_IWOTH)) == 0;
}

bool IsTrustedConfigFile(const std::string& path) {
  std::error_code ec;
  const auto file = std::filesystem::canonical(path, ec);
  return !ec && IsRootOnlyPath(file.string()) &&
         IsRootOnlyPath(file.parent_path().string());
}

std::optional<CachePolicy> ParseCachePolicy(const std::string_view text) {
  if (text == "off") {
    return CachePolicy::kOff;
  }
  if (text == "log") {
    return CachePolicy::kLog;
  }
  if (text == "purge") {
    return CachePolicy::kPurge;
  }
  if (text == "disable") {
    return CachePolicy::kDisable;
  }
  if (text == "exit") {
    return CachePolicy::kExit;
  }
  if (text == "abort") {
    return CachePolicy::kAbort;
  }
  return std::nullopt;
}

const char* CachePolicyName(const CachePolicy policy) {
  switch (policy) {
    case CachePolicy::kOff:
      return "off";
    case CachePolicy::kLog:
      return "log";
    case CachePolicy::kPurge:
      return "purge";
    case CachePolicy::kDisable:
      return "disable";
    case CachePolicy::kExit:
      return "exit";
    case CachePolicy::kAbort:
      return "abort";
  }
  return "?";
}

CachePolicy Stricter(const CachePolicy a, const CachePolicy b) {
  return static_cast<int>(a) >= static_cast<int>(b) ? a : b;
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

SecurityConfig LoadSecurityConfig(const std::string& config_path,
                                  const SecurityConfig& floor,
                                  const FileTrust trusted) {
  // Start from the floor, so every way out below keeps it.
  SecurityConfig config = floor;
  if (config_path.empty()) {
    return config;
  }
  std::error_code ec;
  if (!std::filesystem::exists(config_path, ec)) {
    return config;
  }
  auto result = toml::parse_file(config_path);
  if (!result) {
    ihs::log::error("[security] {}: {}; keeping this build's floor",
                    config_path, result.error().description());
    return config;
  }
  const auto* security = result.table().get_as<toml::table>("security");
  if (security == nullptr) {
    return config;
  }

  ReadPolicy(*security, "tracer_policy", floor.tracer_policy,
             config.tracer_policy);
  if (const auto* interval =
          security->get_as<int64_t>("tracer_check_interval_ms")) {
    const int64_t ms = interval->get();
    const int64_t floor_ms = floor.tracer_check_interval_ms;
    if (ms != 0 && (ms < kMinIntervalMs || ms > kMaxIntervalMs)) {
      ihs::log::error(
          "[security] tracer_check_interval_ms {} is outside 0 or {}..{}; "
          "keeping {}",
          ms, kMinIntervalMs, kMaxIntervalMs, floor_ms);
    } else if (floor_ms != 0 && (ms == 0 || ms > floor_ms)) {
      ihs::log::warn(
          "[security] tracer_check_interval_ms {} is longer than this build's "
          "floor; keeping {}",
          ms, floor_ms);
    } else {
      config.tracer_check_interval_ms = static_cast<uint32_t>(ms);
    }
  }
  if (const auto* deny = security->get_as<bool>("deny_attach")) {
    if (!deny->get() && floor.deny_attach) {
      ihs::log::warn(
          "[security] deny_attach false is below this build's floor; keeping "
          "true");
    }
    config.deny_attach = deny->get() || floor.deny_attach;
  }
  ReadPolicy(*security, "preload_policy", floor.preload_policy,
             config.preload_policy);
  ReadPolicy<CachePolicy>(*security, "cache_policy", ParseCachePolicy,
                          CachePolicyName,
                          "off, log, purge, disable, exit, abort",
                          floor.cache_policy, config.cache_policy);
  if (const auto* dirs =
          security->get_as<toml::array>("preload_trusted_dirs")) {
    if (!trusted(config_path)) {
      ihs::log::warn(
          "[security] preload_trusted_dirs ignored: {} or its directory is "
          "not owned by root, or others can write it",
          config_path);
    } else {
      for (const auto& dir : *dirs) {
        const auto path = dir.value<std::string>();
        std::error_code dir_ec;
        const auto resolved = path && !path->empty() && path->front() == '/'
                                  ? std::filesystem::canonical(*path, dir_ec)
                                  : std::filesystem::path();
        if (resolved.empty() || dir_ec || resolved == "/" ||
            !IsRootOnlyPath(resolved.string())) {
          ihs::log::error(
              "[security] preload_trusted_dirs: skipping '{}': it must be an "
              "existing absolute directory other than /, owned by root and "
              "not writable by others",
              path.value_or(""));
          continue;
        }
        config.preload_trusted_dirs.push_back(resolved.string());
      }
    }
  }
  return config;
}

}  // namespace ihs::security
