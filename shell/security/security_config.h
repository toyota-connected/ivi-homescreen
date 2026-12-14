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

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The process-level [security] table and what a check does when it fires.
// Shared by the hardening checks (#1022, #1023); compiled only with
// BUILD_SECURITY_HARDENING.
namespace ihs::security {

enum class Policy {
  kOff,    // do not check
  kLog,    // log what was found and carry on
  kExit,   // log, then exit with EXIT_FAILURE at once
  kAbort,  // log, then abort() (core dump / crash report where allowed)
};

// "off", "log", "exit" or "abort"; nullopt for anything else.
std::optional<Policy> ParsePolicy(std::string_view text);
const char* PolicyName(Policy policy);

// Applies @p policy to what a check found, one line per finding.  Returns
// whether anything was found; kExit and kAbort do not return when it was.
bool Enforce(Policy policy, const std::vector<std::string>& findings);

struct SecurityConfig {
  // #1022: a ptrace tracer attached to the shell.
  Policy tracer_policy = Policy::kOff;
  // 0 checks at startup only.
  uint32_t tracer_check_interval_ms = 0;
  // prctl(PR_SET_DUMPABLE, 0): a non-root user can no longer attach, and no
  // core is written.
  bool deny_attach = false;

  // #1023: libraries injected through the dynamic loader.
  Policy preload_policy = Policy::kOff;
  // Directories a loaded library may come from, on top of the system library
  // directories, the executable's directory and each bundle's lib directory.
  std::vector<std::string> preload_trusted_dirs;
};

// Reads [security] from @p config_path.  A missing file, table or key keeps
// the default; a bad value is logged and keeps the default.
SecurityConfig LoadSecurityConfig(const std::string& config_path);

}  // namespace ihs::security
