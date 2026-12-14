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

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "security/security_config.h"

// Detects libraries injected into the shell through the dynamic loader
// (#1023): LD_PRELOAD, LD_AUDIT, /etc/ld.so.preload, and any loaded object
// from outside the directories the shell trusts.
//
// A tripwire, not protection: an injected constructor runs before main() and
// can clear the environment, hide itself from the loader's list or patch this
// check.  A read-only rootfs, LSM policy and a service unit that strips LD_*
// are what stop injection.
namespace ihs::security {

// What the check looks at, gathered from the process or made up by a test.
struct PreloadState {
  std::optional<std::string> ld_preload;
  std::optional<std::string> ld_audit;
  std::string ld_so_preload;        // the file's text; empty when absent
  std::vector<std::string> loaded;  // loaded objects, as the loader names them
};

// The process's own state.  @p ld_so_preload_path is a parameter for tests.
PreloadState CurrentPreloadState(
    const std::string& ld_so_preload_path = "/etc/ld.so.preload");

// The directories a loaded object may come from: the system library
// directories, the executable's directory and its lib/, each bundle's lib/,
// and @p extra.  Each is resolved; one that does not exist is left out.
std::vector<std::string> TrustedDirs(
    const std::vector<std::string>& bundle_paths,
    const std::vector<std::string>& extra);

// True when @p dir is owned by root or this user and nobody else can write
// to it.
bool IsSafeDir(const std::string& dir);

// Whether /etc/ld.so.preload text names anything: any word outside a
// comment line.
bool NamesAPreload(std::string_view ld_so_preload);

// One line per problem found in @p state, judged against @p trusted.
std::vector<std::string> FindPreloads(const PreloadState& state,
                                      const std::vector<std::string>& trusted);

// Checks the process now and applies @p config.preload_policy.  @p stage
// names when, for the log ("startup", "engine started").  Returns whether
// anything was found; kExit and kAbort do not return when it was.
bool CheckPreloads(const SecurityConfig& config,
                   const std::vector<std::string>& bundle_paths,
                   std::string_view stage);

}  // namespace ihs::security
