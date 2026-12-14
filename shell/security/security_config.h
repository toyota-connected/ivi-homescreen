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

#include <sys/types.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// The process-level [security] table and what a check does when it fires.
// Shared by the hardening checks (#1022, #1023, #1024); compiled only with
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
// The stricter of two policies (off < log < exit < abort).
Policy Stricter(Policy a, Policy b);

// What the cache check (#1024) does when the engine's persistent cache was
// changed between runs or cannot be verified.  Ordered from weakest to
// strictest.
enum class CachePolicy {
  kOff,      // do not check
  kLog,      // log what was found and use the cache anyway
  kPurge,    // log, delete the cache and start cold
  kDisable,  // log, and run with no persistent cache
  kExit,     // log, then exit with EXIT_FAILURE at once
  kAbort,    // log, then abort()
};

// "off", "log", "purge", "disable", "exit" or "abort"; nullopt otherwise.
std::optional<CachePolicy> ParseCachePolicy(std::string_view text);
const char* CachePolicyName(CachePolicy policy);
CachePolicy Stricter(CachePolicy a, CachePolicy b);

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

  // #1024: the engine's persistent cache changed between runs.
  CachePolicy cache_policy = CachePolicy::kOff;
};

// The least the [security] table may ask for, set at build time
// (SECURITY_TRACER_POLICY, SECURITY_PRELOAD_POLICY, SECURITY_CACHE_POLICY,
// SECURITY_TRACER_CHECK_INTERVAL_MS, SECURITY_DENY_ATTACH).
SecurityConfig BuildFloor();

// Whether an owner and mode belong to a file only root can change: owned by
// root, and neither group nor others can write it.
bool IsRootOnly(uid_t uid, mode_t mode);

// Whether @p path and the directory holding it are both root-only, so the
// file can be trusted to widen what the checks accept.
bool IsTrustedConfigFile(const std::string& path);

using FileTrust = bool (*)(const std::string& path);

// Reads [security] from @p config_path on top of @p floor.  The table can
// make a check stricter than the floor but never weaker; a missing file,
// table or key, a parse error or a bad value leaves the floor.
//
// preload_trusted_dirs widens what the preload check accepts, so it is read
// only when @p trusted says the file is root-only, and each entry must itself
// be a root-only directory other than "/".
SecurityConfig LoadSecurityConfig(const std::string& config_path,
                                  const SecurityConfig& floor = BuildFloor(),
                                  FileTrust trusted = IsTrustedConfigFile);

}  // namespace ihs::security
