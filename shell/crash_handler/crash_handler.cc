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

#include "crash_handler/crash_handler.h"
#include <filesystem>

#include "utils.h"

#include <config/common.h>
#include <cstdlib>
#include <cstring>

#define TOML_EXCEPTIONS 0
#include <tomlplusplus/toml.hpp>

#include "sentry.h"

#if INTEGRATION_TEST_CRASH_HANDLER
volatile auto invalid_mem = reinterpret_cast<void*>(1);

void CrashHandler::trigger_crash() {
  memset(invalid_mem, 1, 100);
}
#endif

CrashHandler::SentryConfig CrashHandler::LoadConfig(
    const std::string& config_path) {
  SentryConfig config;

  // Defaults
  config.release = "";
  config.env = kSentryEnvDefault;

  // DSN from environment variable
  const char* dsn_env = std::getenv("SENTRY_DSN");
  config.dsn = dsn_env ? dsn_env : "";

  if (config_path.empty()) {
    ihs::log::warn("Config path is empty, using defaults");
    return config;
  }

  const std::filesystem::path toml_path(config_path);

  if (!std::filesystem::exists(toml_path)) {
    ihs::log::warn("Global config file not found at {}, using defaults",
                   toml_path.string());
    return config;
  }

  // Parse TOML file
  auto result = toml::parse_file(toml_path.string());
  if (!result) {
    ihs::log::error("TOML parsing failed: {} — {}", toml_path.string(),
                    result.error().description());
    return config;
  }

  auto& tbl = result.table();

  // Extract [sentry] section
  if (auto* sentry_section = tbl.get("sentry")) {
    if (auto* release = sentry_section->as_table()->get("release"))
      config.release = release->value_or("");
    if (auto* env = sentry_section->as_table()->get("env"))
      config.env = env->value_or(kSentryEnvDefault);

    // Extract [sentry.tags] subsection
    if (auto* tags_node = sentry_section->as_table()->get("tags")) {
      if (auto* tags_tbl = tags_node->as_table()) {
        for (auto& [key, val] : *tags_tbl) {
          if (auto str_val = val.value<std::string>())
            config.tags[std::string(key)] = *str_val;
        }
      }
    }

    // Extract [sentry] attachments array
    if (auto* arr_node = sentry_section->as_table()->get("attachments")) {
      if (auto* arr = arr_node->as_array()) {
        for (auto& val : *arr) {
          if (auto str_val = val.value<std::string>())
            config.attachments.push_back(*str_val);
        }
      }
    }
  }

  return config;
}

CrashHandler::CrashHandler(const std::string& config_path) {
  config_ = LoadConfig(config_path);

  if (config_.dsn.empty()) {
    ihs::log::warn("Sentry DSN is empty, crash reports will not be sent");
    return;
  }

  sentry_options_t* options = sentry_options_new();
  if (!options) {
    ihs::log::error("Failed to create Sentry options, likely OOM");
    ihs::log::error("Crash handler will be disabled");
    return;
  }

  sentry_options_set_dsn(options, config_.dsn.c_str());
  auto home_path = Utils::GetConfigHomePath();
  std::filesystem::path db_path = home_path;
  db_path /= ".sentry";
  // kCrashpadBinaryPath is where the handler is expected on the deployed
  // target. If it is missing (relocated install, side-by-side tarball), leave
  // the handler path unset so sentry-native searches next to the executable
  // rather than failing outright.
  if (std::filesystem::exists(kCrashpadBinaryPath)) {
    sentry_options_set_handler_path(options, kCrashpadBinaryPath);
  } else {
    ihs::log::warn(
        "crashpad_handler not found at {}, letting sentry locate it next to "
        "the executable",
        kCrashpadBinaryPath);
  }
  sentry_options_set_database_path(options, db_path.c_str());

  sentry_options_set_release(options, config_.release.c_str());
  sentry_options_set_environment(options, config_.env.c_str());

  // Apply attachments
  for (auto& attachment : config_.attachments) {
    std::filesystem::path attachment_path(attachment);
    if (exists(attachment_path)) {
      sentry_options_add_attachment(options, attachment_path.c_str());
    }
  }

  sentry_options_set_symbolize_stacktraces(options, true);
  sentry_options_set_debug(options, 0);

  if (sentry_init(options) != 0) {
    ihs::log::error("sentry_init() failed, crash reports will not be sent");
    return;
  }
  initialized_ = true;

  // Apply tags (must be called after sentry_init)
  for (auto& [tag_name, tag_val] : config_.tags) {
    sentry_set_tag(tag_name.c_str(), tag_val.c_str());
  }
}

CrashHandler::~CrashHandler() {
  if (initialized_) {
    sentry_close();
  }
}
