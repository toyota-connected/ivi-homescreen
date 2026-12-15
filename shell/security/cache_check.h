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
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cache_dir.h"
#include "security/security_config.h"

// #1024: notice when the engine's persistent cache changed between runs.
//
// The engine keeps its cache under <cache root>/flutter_engine.  On a clean
// shutdown the shell records every entry there (inode, size, ctime, mode,
// owner) in a manifest; at the next start it compares the directory with it.
// Only that directory is read, written or purged: the cache root is the config
// home, which other things may share.
namespace ihs::security {

// The engine's directory under the cache root (common/graphics/
// persistent_cache.cc in the engine).
inline constexpr char kEngineCacheDir[] = "flutter_engine";
// Ours, at the top of that directory, and left out of the walk.
inline constexpr char kCacheManifest[] = ".ihs-manifest";
inline constexpr char kCacheManifestTmp[] = ".ihs-manifest.tmp";
inline constexpr char kCacheLock[] = ".ihs-lock";
// The record shipped with a read-only cache: sha256sum output, one line per
// file.  Inodes and ctimes change when files are copied into an image, so it
// holds content hashes instead.
inline constexpr char kCacheSums[] = ".ihs-sha256sums";
// A shipped cache is a few MB; this bounds what is hashed before the engine
// starts.
inline constexpr uint64_t kMaxHashBytes = 256 * 1024 * 1024;

struct CacheEntry {
  char type = 'f';  // 'd' directory, 'f' regular file
  uint64_t ino = 0;
  // Files only: a directory's size and ctime change whenever an entry is
  // added or removed, and the entries are compared one by one anyway.
  uint64_t size = 0;
  int64_t ctime_ns = 0;
  uint32_t mode = 0;  // permission bits
  uint32_t uid = 0;

  bool operator==(const CacheEntry& other) const;
  bool operator!=(const CacheEntry& other) const { return !(*this == other); }
};

// Keyed by the path relative to the engine directory; "." is the directory.
using CacheTree = std::map<std::string, CacheEntry>;

struct CacheScan {
  CacheTree tree;
  // Symbolic links, special files, foreign owners, entries others can write.
  std::vector<std::string> findings;
};

// Walks the directory open on @p dir_fd without following links.  An entry
// must be owned by @p owner, or by root when @p allow_root (a cache shipped
// read-only in the image).  An entry others can write is reported only when
// others can reach it: a directory without group or other search permission
// closes off everything below it.
CacheScan ScanCacheDir(int dir_fd, uid_t owner, bool allow_root);
// The same, opening @p dir with O_NOFOLLOW; a path that is not a directory
// is a finding.
CacheScan ScanCacheDir(const std::filesystem::path& dir,
                       uid_t owner,
                       bool allow_root);

// Walks @p path from / and returns a finding for each directory or link on the
// way that someone other than @p owner or root could use to put something
// else at @p path: one they own, or a directory they can write.  A sticky
// directory such as /tmp passes, since others cannot rename or remove what is
// not theirs there.  Links are followed, and where they lead is checked too.
std::vector<std::string> CheckPathOwners(const std::filesystem::path& path,
                                         uid_t owner);

std::string FormatManifest(const CacheTree& tree);
// nullopt when @p text is not a manifest this version wrote.
std::optional<CacheTree> ParseManifest(std::string_view text);

// One finding per entry added, removed or changed since @p recorded.
std::vector<std::string> CompareToManifest(const CacheTree& recorded,
                                           const CacheTree& now);

// Path to SHA-256 in lower-case hex.
using CacheSums = std::map<std::string, std::string>;

// Reads what `find . -type f | xargs sha256sum` prints, with or without the
// leading "./".  nullopt when a line is anything else or a path repeats.
std::optional<CacheSums> ParseSums(std::string_view text);

// Hashes every file in @p tree, read below @p dir_fd, and returns one finding
// per file added, removed or changed since @p recorded.  A tree larger than
// @p max_bytes is one finding, and nothing in it is read.
std::vector<std::string> CompareToSums(const CacheSums& recorded,
                                       const CacheTree& tree,
                                       int dir_fd,
                                       uint64_t max_bytes = kMaxHashBytes);

// Removes everything in the engine directory except the lock, and makes the
// directory 0700.  A path that is not a directory is replaced with an empty
// one.  False if anything is left.
bool PurgeCacheDir(const std::filesystem::path& dir);

// Checks the engine cache under @p root before any engine starts, and applies
// config.cache_policy to what it finds.  A root that others could swap is not
// used or purged: a purge would not stop it from happening again.  A writable
// cache is locked for the life of the guard; a second shell sharing it leaves
// it alone and, unless the policy is log, runs without a persistent cache.  Its
// manifest is removed: a run that does not reach RecordCleanShutdown leaves
// none, and the next start treats the cache as unverified, not tampered.
// A read-only cache is compared with the kCacheSums shipped in it instead, and
// is never written; without one it is unverified too.
class CacheGuard {
 public:
  CacheGuard(const SecurityConfig& config, const CacheDir& root);
  ~CacheGuard();
  CacheGuard(const CacheGuard&) = delete;
  CacheGuard& operator=(const CacheGuard&) = delete;

  // Records the cache as the engines left it.  Call after every engine has
  // shut down, and only on a clean shutdown.
  void RecordCleanShutdown();

 private:
  void Check(const SecurityConfig& config, const CacheDir& root);
  void CheckReadOnly(CachePolicy policy);
  // @p unverified says why the cache cannot be vouched for; empty when it can.
  void Act(CachePolicy policy,
           const std::vector<std::string>& findings,
           const std::string& unverified);
  bool OpenAndLock();

  std::filesystem::path dir_;
  int dir_fd_ = -1;
  int lock_fd_ = -1;
  bool read_only_ = false;
  bool record_ = false;
};

}  // namespace ihs::security
