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

#include <config/common.h>

#include <map>
#include <string>
#include <vector>

class CrashHandler {
 public:
  // |config_path| is the full path to the config.toml holding the process-level
  // [sentry] table (the --config master file when given, else the first
  // bundle's config.toml).
  explicit CrashHandler(const std::string& config_path);

  ~CrashHandler();

#if INTEGRATION_TEST_CRASH_HANDLER
  static void trigger_crash();
#endif

  // True once sentry is running, i.e. a crash will be reported.
  [[nodiscard]] bool active() const { return initialized_; }

  CrashHandler(const CrashHandler&) = delete;
  CrashHandler& operator=(const CrashHandler&) = delete;

 private:
  struct SentryConfig {
    std::string dsn;
    std::string release;
    std::string env;
    std::map<std::string, std::string> tags;
    std::vector<std::string> attachments;
  };

  static SentryConfig LoadConfig(const std::string& config_path);

  SentryConfig config_;
  bool initialized_ = false;
};
