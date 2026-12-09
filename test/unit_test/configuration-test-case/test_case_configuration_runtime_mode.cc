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

// [view.engine] runtime_mode (#977): "debug" or "jit_release". Anything else
// is ignored with a warning, so a typo cannot pass for either.

#include "gtest/gtest.h"

#include <optional>
#include <string>

#include <configuration/configuration.h>

namespace {

Configuration::Config ParseView(const std::string& doc) {
  Configuration::Config config{};
  toml::parse_result parsed = toml::parse(doc);
  EXPECT_TRUE(parsed) << "test TOML failed to parse";
  if (!parsed) {
    return config;
  }
  toml::table tbl = std::move(parsed).table();
  if (toml::table* view = tbl["view"].as_table()) {
    Configuration::get_view_parameters(view, config);
  }
  return config;
}

}  // namespace

TEST(HomescreenConfigurationRuntimeMode, AbsentLeavesItUnset) {
  EXPECT_FALSE(ParseView("[view]\n").view.runtime_mode.has_value());
}

TEST(HomescreenConfigurationRuntimeMode, AcceptsBothModes) {
  EXPECT_EQ(ParseView("[view.engine]\nruntime_mode = \"jit_release\"\n")
                .view.runtime_mode,
            std::optional<std::string>(Configuration::kRuntimeModeJitRelease));
  EXPECT_EQ(
      ParseView("[view.engine]\nruntime_mode = \"debug\"\n").view.runtime_mode,
      std::optional<std::string>(Configuration::kRuntimeModeDebug));
}

// AOT modes are detected, not configured; a misspelling is not a mode.
TEST(HomescreenConfigurationRuntimeMode, IgnoresAnythingElse) {
  for (const char* doc : {"[view.engine]\nruntime_mode = \"release\"\n",
                          "[view.engine]\nruntime_mode = \"jit-release\"\n",
                          "[view.engine]\nruntime_mode = 1\n"}) {
    EXPECT_FALSE(ParseView(doc).view.runtime_mode.has_value()) << doc;
  }
}
