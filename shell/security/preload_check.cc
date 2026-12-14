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

#include "security/preload_check.h"

#include <link.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "logging/logger.hpp"
#include "logging/logging.h"

namespace ihs::security {

namespace {

// Where a distribution keeps its libraries.  Multiarch directories
// (/usr/lib/aarch64-linux-gnu) and driver directories (dri, gstreamer-1.0,
// the Vulkan ICDs) sit under these.
constexpr const char* kSystemLibDirs[] = {
    "/lib",       "/lib64",         "/usr/lib",
    "/usr/lib64", "/usr/local/lib", "/usr/local/lib64",
};

std::optional<std::string> Env(const char* name) {
  const char* value = std::getenv(name);
  if (value == nullptr) {
    return std::nullopt;
  }
  return std::string(value);
}

std::string ReadFile(const std::string& path) {
  std::ifstream in(path);
  if (!in) {
    return {};
  }
  std::ostringstream out;
  out << in.rdbuf();
  return out.str();
}

std::optional<std::string> Resolve(const std::string& path) {
  std::error_code ec;
  auto resolved = std::filesystem::canonical(path, ec);
  if (ec) {
    return std::nullopt;
  }
  return resolved.string();
}

// Whether @p path is @p dir or below it, by whole components.
bool IsUnder(const std::string& path, const std::string& dir) {
  if (dir == "/") {
    return true;
  }
  return path.size() > dir.size() && path.compare(0, dir.size(), dir) == 0 &&
         path[dir.size()] == '/';
}

int CollectLoaded(dl_phdr_info* info, size_t /*size*/, void* data) {
  auto* loaded = static_cast<std::vector<std::string>*>(data);
  // The executable has an empty name and the vDSO a bare one; neither is a
  // file the loader read.
  if (info->dlpi_name != nullptr &&
      std::string_view(info->dlpi_name).find('/') != std::string_view::npos) {
    loaded->emplace_back(info->dlpi_name);
  }
  return 0;
}

}  // namespace

PreloadState CurrentPreloadState(const std::string& ld_so_preload_path) {
  PreloadState state;
  state.ld_preload = Env("LD_PRELOAD");
  state.ld_audit = Env("LD_AUDIT");
  state.ld_so_preload = ReadFile(ld_so_preload_path);
  dl_iterate_phdr(CollectLoaded, &state.loaded);
  return state;
}

std::vector<std::string> TrustedDirs(
    const std::vector<std::string>& bundle_paths,
    const std::vector<std::string>& extra) {
  std::vector<std::string> candidates(std::begin(kSystemLibDirs),
                                      std::end(kSystemLibDirs));
  std::error_code ec;
  // The executable's rpath is $ORIGIN/lib:$ORIGIN.
  if (const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
      !ec) {
    candidates.push_back(self.parent_path().string());
    candidates.push_back((self.parent_path() / "lib").string());
  }
  for (const auto& bundle : bundle_paths) {
    if (!bundle.empty()) {
      candidates.push_back(bundle + "/lib");
    }
  }
  candidates.insert(candidates.end(), extra.begin(), extra.end());

  std::vector<std::string> trusted;
  for (const auto& candidate : candidates) {
    if (const auto dir = Resolve(candidate);
        dir &&
        std::find(trusted.begin(), trusted.end(), *dir) == trusted.end()) {
      trusted.push_back(*dir);
    }
  }
  return trusted;
}

bool IsSafeDir(const std::string& dir) {
  struct stat st{};
  if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
    return false;
  }
  const bool owner_ok = st.st_uid == 0 || st.st_uid == geteuid();
  return owner_ok && (st.st_mode & S_IWOTH) == 0;
}

bool NamesAPreload(const std::string_view ld_so_preload) {
  size_t pos = 0;
  while (pos < ld_so_preload.size()) {
    const size_t eol =
        std::min(ld_so_preload.find('\n', pos), ld_so_preload.size());
    std::string_view line = ld_so_preload.substr(pos, eol - pos);
    pos = eol + 1;
    const size_t first = line.find_first_not_of(" \t\r:");
    if (first != std::string_view::npos && line[first] != '#') {
      return true;
    }
  }
  return false;
}

std::vector<std::string> FindPreloads(const PreloadState& state,
                                      const std::vector<std::string>& trusted) {
  std::vector<std::string> findings;
  if (state.ld_preload && !state.ld_preload->empty()) {
    findings.push_back("LD_PRELOAD is set: " + *state.ld_preload);
  }
  if (state.ld_audit && !state.ld_audit->empty()) {
    findings.push_back("LD_AUDIT is set: " + *state.ld_audit);
  }
  if (NamesAPreload(state.ld_so_preload)) {
    findings.emplace_back("/etc/ld.so.preload names a library");
  }
  for (const auto& object : state.loaded) {
    const auto path = Resolve(object);
    if (!path) {
      findings.push_back("loaded object cannot be resolved: " + object);
      continue;
    }
    const std::string dir = std::filesystem::path(*path).parent_path();
    const bool under_trusted = std::any_of(
        trusted.begin(), trusted.end(), [&dir](const std::string& root) {
          return dir == root || IsUnder(dir, root);
        });
    if (!under_trusted) {
      findings.push_back("loaded from an untrusted directory: " + *path);
    } else if (!IsSafeDir(dir)) {
      findings.push_back("loaded from a directory others can write: " + *path);
    }
  }
  return findings;
}

bool CheckPreloads(const SecurityConfig& config,
                   const std::vector<std::string>& bundle_paths,
                   const std::string_view stage) {
  if (config.preload_policy == Policy::kOff) {
    return false;
  }
  if (const auto path = Env("LD_LIBRARY_PATH"); path && !path->empty()) {
    // Developer runs and some bundles use it; what it loads is judged below.
    ihs::log::info("[security] LD_LIBRARY_PATH is set: {}", *path);
  }
  const auto state = CurrentPreloadState();
  const auto findings = FindPreloads(
      state, TrustedDirs(bundle_paths, config.preload_trusted_dirs));
  if (findings.empty()) {
    ihs::log::info("[security] preload check ({}): {} objects, none injected",
                   stage, state.loaded.size());
    return false;
  }
  ihs::log::error("[security] preload check ({}): {} finding(s)", stage,
                  findings.size());
  return Enforce(config.preload_policy, findings);
}

}  // namespace ihs::security
