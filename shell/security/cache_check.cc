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

#include "security/cache_check.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <system_error>
#include <thread>

#include "logging/logger.hpp"
#include "logging/logging.h"
#include "security/sha256.h"

namespace ihs::security {

namespace {

constexpr char kManifestHeader[] = "ihs-cache-manifest 1";
// Bounds on the walk, so a hostile or runaway tree cannot stall startup.
constexpr size_t kMaxEntries = 100000;
constexpr int kMaxDepth = 32;
constexpr size_t kMaxManifestBytes = 16 * 1024 * 1024;

bool IsOurs(const std::string_view name) {
  return name == kCacheManifest || name == kCacheManifestTmp ||
         name == kCacheLock || name == kCacheSums;
}

void CloseFd(int& fd) {
  if (fd >= 0) {
    ::close(fd);
    fd = -1;
  }
}

CacheEntry EntryFor(const struct stat& st) {
  CacheEntry entry;
  entry.type = S_ISDIR(st.st_mode) ? 'd' : 'f';
  entry.ino = st.st_ino;
  if (entry.type == 'f') {
    entry.size = static_cast<uint64_t>(st.st_size);
    entry.ctime_ns = static_cast<int64_t>(st.st_ctim.tv_sec) * 1000000000 +
                     st.st_ctim.tv_nsec;
  }
  entry.mode = st.st_mode & 07777;
  entry.uid = st.st_uid;
  return entry;
}

// Walks a directory tree without following links or recursing: each
// directory still to list sits on a stack with a descriptor of its own.
class Walker {
 public:
  Walker(const uid_t owner, const bool allow_root, CacheScan& out)
      : owner_(owner), allow_root_(allow_root), out_(out) {}

  void Walk(const int root_fd, const struct stat& root_st) {
    // fdopendir takes the descriptor it is given, so the root gets its own.
    const int fd = ::dup(root_fd);
    if (fd < 0) {
      out_.findings.emplace_back("cannot list: .");
      return;
    }
    if (!Record(".", root_st, true)) {
      ::close(fd);
      return;
    }
    stack_.push_back({fd, ".", Inner(true, root_st), 0});
    while (!stack_.empty()) {
      const Pending dir = std::move(stack_.back());
      stack_.pop_back();
      List(dir);
    }
  }

 private:
  struct Pending {
    int fd;
    std::string rel;
    bool reachable;  // whether others can get to the entries in it
    int depth;
  };

  static bool Inner(const bool reachable, const struct stat& st) {
    return reachable && (st.st_mode & (S_IXGRP | S_IXOTH)) != 0;
  }

  // Adds an entry and checks who can change it.  False once the walk has
  // reached its bound.
  bool Record(const std::string& rel,
              const struct stat& st,
              const bool reachable) {
    if (out_.tree.size() >= kMaxEntries) {
      if (!truncated_) {
        truncated_ = true;
        out_.findings.push_back("more than " + std::to_string(kMaxEntries) +
                                " entries; the rest were not checked");
      }
      return false;
    }
    out_.tree.emplace(rel, EntryFor(st));
    if (st.st_uid != owner_ && !(allow_root_ && st.st_uid == 0)) {
      std::string finding = "owned by uid ";
      finding += std::to_string(st.st_uid);
      finding += ": ";
      finding += rel;
      out_.findings.push_back(std::move(finding));
    }
    if (reachable && (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
      out_.findings.push_back("others can write: " + rel);
    }
    return true;
  }

  void List(const Pending& dir) {
    DIR* stream = ::fdopendir(dir.fd);
    if (stream == nullptr) {
      ::close(dir.fd);
      out_.findings.push_back("cannot list: " + dir.rel);
      return;
    }
    // The root's descriptor is a dup, which shares the file offset: a
    // directory read before -- the startup scan, on the fd the guard keeps --
    // would otherwise read as empty.
    ::rewinddir(stream);
    const int fd = ::dirfd(stream);
    while (const dirent* ent = ::readdir(stream)) {
      const std::string_view name(ent->d_name);
      if (name == "." || name == ".." || (dir.rel == "." && IsOurs(name))) {
        continue;
      }
      if (name.find('\n') != std::string_view::npos) {
        out_.findings.push_back("a name contains a newline in: " + dir.rel);
        continue;
      }
      std::string child = dir.rel == "." ? std::string(name) : dir.rel;
      if (dir.rel != ".") {
        child += '/';
        child += name;
      }
      struct stat st{};
      if (::fstatat(fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        out_.findings.push_back("cannot stat: " + child);
        continue;
      }
      if (S_ISLNK(st.st_mode)) {
        out_.findings.push_back("symbolic link: " + child);
        continue;
      }
      if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
        out_.findings.push_back("not a file or directory: " + child);
        continue;
      }
      if (!Record(child, st, dir.reachable)) {
        break;
      }
      if (S_ISREG(st.st_mode)) {
        continue;
      }
      if (dir.depth + 1 >= kMaxDepth) {
        out_.findings.push_back("nested too deeply; not checked below: " +
                                child);
        continue;
      }
      const int child_fd = ::openat(
          fd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (child_fd < 0) {
        out_.findings.push_back("cannot open: " + child);
        continue;
      }
      stack_.push_back({child_fd, std::move(child), Inner(dir.reachable, st),
                        dir.depth + 1});
    }
    ::closedir(stream);
  }

  uid_t owner_;
  bool allow_root_;
  CacheScan& out_;
  std::vector<Pending> stack_;
  bool truncated_ = false;
};

// Reads the next space-separated number from @p text in @p base.
template <typename T>
bool NextNumber(std::string_view& text, T& out, const int base = 10) {
  const auto* end = text.data() + text.size();
  const auto [ptr, ec] = std::from_chars(text.data(), end, out, base);
  if (ec != std::errc() || ptr == end || *ptr != ' ') {
    return false;
  }
  text.remove_prefix(static_cast<size_t>(ptr - text.data()) + 1);
  return true;
}

struct RecordText {
  bool present = false;
  std::string text;
  // Why a record that is present cannot be used; empty when it can.
  std::string problem;
};

// Reads one of our records in @p dir_fd.  O_NONBLOCK so a FIFO put there
// cannot hang the open.
RecordText ReadRecord(const int dir_fd,
                      const char* name,
                      const uid_t owner,
                      const bool allow_root) {
  RecordText record;
  const int fd =
      ::openat(dir_fd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    const int error = errno;
    record.present = error != ENOENT;
    if (error == ELOOP) {
      record.problem = "is a symbolic link";
    } else if (record.present) {
      record.problem = std::string("cannot be read: ") + std::strerror(error);
    }
    return record;
  }
  record.present = true;
  struct stat st{};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    record.problem = "is not a file";
  } else if (st.st_uid != owner && !(allow_root && st.st_uid == 0)) {
    record.problem = "is owned by uid " + std::to_string(st.st_uid);
  } else if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
    record.problem = "can be written by others";
  } else if (static_cast<size_t>(st.st_size) > kMaxManifestBytes) {
    record.problem = "is too large";
  } else {
    record.text.resize(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < record.text.size()) {
      const ssize_t n =
          ::read(fd, record.text.data() + got, record.text.size() - got);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        record.problem = "cannot be read in full";
        break;
      }
      got += static_cast<size_t>(n);
    }
  }
  ::close(fd);
  return record;
}

// A shell that was just killed can hold its lock for a moment after it is
// reaped, so a restart right behind it waits briefly before deciding the cache
// is in use.
bool TakeLock(const int fd) {
  constexpr int kTries = 20;
  constexpr auto kWait = std::chrono::milliseconds(25);
  for (int i = 0; i < kTries; ++i) {
    if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
      return true;
    }
    if (errno != EWOULDBLOCK && errno != EINTR) {
      return false;
    }
    std::this_thread::sleep_for(kWait);
  }
  return false;
}

// The SHA-256 of a file below @p dir_fd.  nullopt, with the reason in
// @p problem, when it cannot be read or has grown past @p size since the walk.
std::optional<std::string> HashFile(const int dir_fd,
                                    const std::string& path,
                                    uint64_t size,
                                    std::string& problem) {
  const int fd = ::openat(dir_fd, path.c_str(),
                          O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    problem = std::strerror(errno);
    return std::nullopt;
  }
  Sha256 hash;
  std::vector<char> buffer(size_t{64} * 1024);
  bool done = false;
  while (!done) {
    const ssize_t n = ::read(fd, buffer.data(), buffer.size());
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0) {
      problem = std::strerror(errno);
      break;
    }
    if (static_cast<uint64_t>(n) > size) {
      problem = "it is growing";
      break;
    }
    size -= static_cast<uint64_t>(n);
    hash.Update(buffer.data(), static_cast<size_t>(n));
    done = n == 0;
  }
  ::close(fd);
  if (!done) {
    return std::nullopt;
  }
  return hash.HexDigest();
}

bool WriteAll(const int fd, const std::string& text) {
  size_t done = 0;
  while (done < text.size()) {
    const ssize_t n = ::write(fd, text.data() + done, text.size() - done);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      return false;
    }
    done += static_cast<size_t>(n);
  }
  return true;
}

}  // namespace

bool CacheEntry::operator==(const CacheEntry& other) const {
  return type == other.type && ino == other.ino && size == other.size &&
         ctime_ns == other.ctime_ns && mode == other.mode && uid == other.uid;
}

CacheScan ScanCacheDir(const int dir_fd,
                       const uid_t owner,
                       const bool allow_root) {
  CacheScan scan;
  struct stat st{};
  if (::fstat(dir_fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
    scan.findings.emplace_back("the cache is not a directory");
    return scan;
  }
  Walker(owner, allow_root, scan).Walk(dir_fd, st);
  return scan;
}

CacheScan ScanCacheDir(const std::filesystem::path& dir,
                       const uid_t owner,
                       const bool allow_root) {
  const int fd =
      ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    CacheScan scan;
    scan.findings.push_back(dir.string() +
                            " is not a directory, or is a symbolic link");
    return scan;
  }
  auto scan = ScanCacheDir(fd, owner, allow_root);
  ::close(fd);
  return scan;
}

std::vector<std::string> CheckPathOwners(const std::filesystem::path& path,
                                         const uid_t owner) {
  // As many as the kernel follows in one path.
  constexpr int kMaxLinks = 40;
  std::vector<std::string> findings;
  if (!path.is_absolute()) {
    findings.push_back("not an absolute path: " + path.string());
    return findings;
  }
  // The components still to visit, the next one last.
  std::vector<std::filesystem::path> todo;
  const auto push = [&todo](const std::filesystem::path& more) {
    const auto relative = more.relative_path();
    const std::vector<std::filesystem::path> parts(relative.begin(),
                                                   relative.end());
    todo.insert(todo.end(), parts.rbegin(), parts.rend());
  };
  push(path);
  std::filesystem::path at = "/";
  int links = 0;
  for (;;) {
    struct stat st{};
    if (::lstat(at.c_str(), &st) != 0) {
      const int error = errno;
      findings.push_back("cannot check " + at.string() + ": " +
                         std::strerror(error));
      return findings;
    }
    if (st.st_uid != owner && st.st_uid != 0) {
      findings.push_back(at.string() + " is owned by uid " +
                         std::to_string(st.st_uid) +
                         ", who could replace the cache");
    }
    if (S_ISLNK(st.st_mode)) {
      std::error_code ec;
      const auto target = std::filesystem::read_symlink(at, ec);
      if (ec || ++links > kMaxLinks) {
        findings.push_back("cannot follow " + at.string());
        return findings;
      }
      push(target);
      at = target.is_absolute() ? std::filesystem::path("/") : at.parent_path();
    } else if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0 &&
               (st.st_mode & S_ISVTX) == 0) {
      findings.push_back("others can write " + at.string() +
                         ", so they could replace the cache");
    }
    // An empty component is a trailing slash.
    while (!todo.empty() && (todo.back().empty() || todo.back() == ".")) {
      todo.pop_back();
    }
    if (todo.empty()) {
      return findings;
    }
    at = todo.back() == ".." ? at.parent_path() : at / todo.back();
    todo.pop_back();
  }
}

std::string FormatManifest(const CacheTree& tree) {
  std::string out = std::string(kManifestHeader) + "\n";
  char line[128];
  for (const auto& [path, e] : tree) {
    std::snprintf(line, sizeof(line),
                  "%c %" PRIu64 " %" PRIu64 " %" PRId64 " %o %u ", e.type,
                  e.ino, e.size, e.ctime_ns, e.mode, e.uid);
    out += line;
    out += path;
    out += '\n';
  }
  return out;
}

std::optional<CacheTree> ParseManifest(const std::string_view text) {
  std::istringstream in{std::string(text)};
  std::string line;
  if (!std::getline(in, line) || line != kManifestHeader) {
    return std::nullopt;
  }
  CacheTree tree;
  while (std::getline(in, line)) {
    std::string_view rest(line);
    CacheEntry e;
    if (rest.size() < 2 || (rest[0] != 'd' && rest[0] != 'f') ||
        rest[1] != ' ') {
      return std::nullopt;
    }
    e.type = rest[0];
    rest.remove_prefix(2);
    if (!NextNumber(rest, e.ino) || !NextNumber(rest, e.size) ||
        !NextNumber(rest, e.ctime_ns) || !NextNumber(rest, e.mode, 8) ||
        !NextNumber(rest, e.uid) || rest.empty()) {
      return std::nullopt;
    }
    if (!tree.emplace(std::string(rest), e).second) {
      return std::nullopt;
    }
  }
  return tree;
}

std::vector<std::string> CompareToManifest(const CacheTree& recorded,
                                           const CacheTree& now) {
  std::vector<std::string> findings;
  for (const auto& [path, was] : recorded) {
    const auto it = now.find(path);
    if (it == now.end()) {
      findings.push_back("removed since the last clean shutdown: " + path);
      continue;
    }
    const auto& is = it->second;
    if (was == is) {
      continue;
    }
    std::string what;
    const auto add = [&what](const char* field) {
      if (!what.empty()) {
        what += ", ";
      }
      what += field;
    };
    if (was.type != is.type) {
      add("type");
    }
    if (was.ino != is.ino) {
      add("inode");
    }
    if (was.size != is.size) {
      add("size");
    }
    if (was.ctime_ns != is.ctime_ns) {
      add("ctime");
    }
    if (was.mode != is.mode) {
      add("mode");
    }
    if (was.uid != is.uid) {
      add("owner");
    }
    std::string finding = "changed since the last clean shutdown (";
    finding += what;
    finding += "): ";
    finding += path;
    findings.push_back(std::move(finding));
  }
  for (const auto& [path, is] : now) {
    if (recorded.find(path) == recorded.end()) {
      findings.push_back("added since the last clean shutdown: " + path);
    }
  }
  return findings;
}

std::optional<CacheSums> ParseSums(const std::string_view text) {
  constexpr size_t kHexSize = 64;
  std::istringstream in{std::string(text)};
  std::string line;
  CacheSums sums;
  while (std::getline(in, line)) {
    // "<hex>  <path>", or "<hex> *<path>" for sha256sum --binary.
    if (line.size() <= kHexSize + 2 ||
        line.find_first_not_of("0123456789abcdef") != kHexSize ||
        line[kHexSize] != ' ' ||
        (line[kHexSize + 1] != ' ' && line[kHexSize + 1] != '*')) {
      return std::nullopt;
    }
    std::string path = line.substr(kHexSize + 2);
    if (path.compare(0, 2, "./") == 0) {
      path.erase(0, 2);
    }
    if (path.empty() ||
        !sums.emplace(std::move(path), line.substr(0, kHexSize)).second) {
      return std::nullopt;
    }
  }
  return sums;
}

std::vector<std::string> CompareToSums(const CacheSums& recorded,
                                       const CacheTree& tree,
                                       const int dir_fd,
                                       const uint64_t max_bytes) {
  std::vector<std::string> findings;
  uint64_t total = 0;
  for (const auto& [path, entry] : tree) {
    total += entry.size;
  }
  if (total > max_bytes) {
    findings.push_back("too large to check: " + std::to_string(total) +
                       " bytes, and the limit is " + std::to_string(max_bytes));
    return findings;
  }
  for (const auto& [path, entry] : tree) {
    if (entry.type != 'f') {
      continue;
    }
    const auto it = recorded.find(path);
    if (it == recorded.end()) {
      findings.push_back("not in the shipped record: " + path);
      continue;
    }
    std::string problem;
    const auto digest = HashFile(dir_fd, path, entry.size, problem);
    if (!digest) {
      std::string finding = "cannot be read (";
      finding += problem;
      finding += "): ";
      finding += path;
      findings.push_back(std::move(finding));
    } else if (*digest != it->second) {
      findings.push_back("does not match the shipped record: " + path);
    }
  }
  for (const auto& [path, digest] : recorded) {
    const auto it = tree.find(path);
    if (it == tree.end() || it->second.type != 'f') {
      findings.push_back("in the shipped record but missing: " + path);
    }
  }
  return findings;
}

bool PurgeCacheDir(const std::filesystem::path& dir) {
  std::error_code ec;
  const auto status = std::filesystem::symlink_status(dir, ec);
  if (!ec && std::filesystem::exists(status) &&
      !std::filesystem::is_directory(status)) {
    // A link or a file where the directory should be: remove it, not what a
    // link points to.
    std::filesystem::remove(dir, ec);
    if (ec) {
      return false;
    }
  }
  if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
    return false;
  }
  bool ok = true;
  for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
       it.increment(ec)) {
    if (it->path().filename() == kCacheLock) {
      continue;
    }
    // remove_all does not follow links.
    std::error_code rm_ec;
    std::filesystem::remove_all(it->path(), rm_ec);
    ok = ok && !rm_ec;
  }
  if (ec) {
    return false;
  }
  const int fd =
      ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  struct stat st{};
  ok = ok && ::fstat(fd, &st) == 0 && st.st_uid == ::geteuid() &&
       ::fchmod(fd, 0700) == 0;
  ::close(fd);
  return ok;
}

CacheGuard::CacheGuard(const SecurityConfig& config, const CacheDir& root) {
  Check(config, root);
}

CacheGuard::~CacheGuard() {
  CloseFd(lock_fd_);  // closing it releases the lock
  CloseFd(dir_fd_);
}

bool CacheGuard::OpenAndLock() {
  CloseFd(lock_fd_);
  CloseFd(dir_fd_);
  if (::mkdir(dir_.c_str(), 0700) != 0 && errno != EEXIST) {
    return false;
  }
  dir_fd_ =
      ::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dir_fd_ < 0) {
    return false;
  }
  lock_fd_ = ::openat(dir_fd_, kCacheLock,
                      O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  return lock_fd_ >= 0;
}

void CacheGuard::Check(const SecurityConfig& config, const CacheDir& root) {
  const CachePolicy policy = config.cache_policy;
  if (policy == CachePolicy::kOff || !root.usable()) {
    return;
  }
  const auto start = std::chrono::steady_clock::now();
  dir_ = root.path / kEngineCacheDir;
  const uid_t euid = ::geteuid();

  // Every check below is on what is there now.  It holds only while nobody
  // else can put another directory in its place.
  if (const auto findings = CheckPathOwners(root.path, euid);
      !findings.empty()) {
    Act(policy == CachePolicy::kPurge ? CachePolicy::kDisable : policy,
        findings, {});
    if (policy != CachePolicy::kLog) {
      return;
    }
  }

  read_only_ = root.state == CacheDirState::kReadOnly;
  if (read_only_) {
    CheckReadOnly(policy);
    return;
  }

  if (!OpenAndLock()) {
    // A link or a file where the directory should be is the likely reason.
    Act(policy,
        {dir_.string() + " is not a directory the shell can lock, or is a "
                         "symbolic link"},
        {});
    return;
  }
  if (!TakeLock(lock_fd_)) {
    // Another shell is using the cache, so this one cannot vouch for it.
    ihs::log::warn(
        "[security] cache: another shell is using {}; not checking it. Give "
        "each shell its own IVI_CACHE_PATH",
        dir_.string());
    CloseFd(lock_fd_);
    CloseFd(dir_fd_);
    if (policy != CachePolicy::kLog) {
      DisableEngineCache();
      ihs::log::warn("[security] cache: running without a persistent cache");
    }
    return;
  }

  auto scan = ScanCacheDir(dir_fd_, euid, false);
  const auto manifest = ReadRecord(dir_fd_, kCacheManifest, euid, false);
  // From here a run that does not reach RecordCleanShutdown leaves no
  // manifest behind.
  if (manifest.present && ::unlinkat(dir_fd_, kCacheManifest, 0) != 0) {
    scan.findings.emplace_back("cannot remove the manifest");
  }

  std::string unverified;
  auto findings = std::move(scan.findings);
  if (!manifest.present) {
    // Only the directory itself means there is nothing to verify.
    if (scan.tree.size() > 1) {
      unverified = "no record of a clean shutdown";
    }
  } else if (!manifest.problem.empty()) {
    findings.push_back("the manifest " + manifest.problem);
  } else if (const auto recorded = ParseManifest(manifest.text)) {
    const auto changes = CompareToManifest(*recorded, scan.tree);
    findings.insert(findings.end(), changes.begin(), changes.end());
  } else {
    findings.emplace_back("the manifest is not one this shell wrote");
  }

  record_ = true;
  Act(policy, findings, unverified);
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count();
  ihs::log::info("[security] cache: checked {} in {} us ({} entries)",
                 dir_.string(), us, scan.tree.size());
}

void CacheGuard::CheckReadOnly(const CachePolicy policy) {
  // Shipped in the image: nothing to lock, and the files belong to whoever
  // built it.  Check who can change them, then what is in them.
  const auto start = std::chrono::steady_clock::now();
  const uid_t euid = ::geteuid();
  int fd =
      ::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    const int error = errno;
    if (error != ENOENT) {
      Act(policy,
          {dir_.string() +
           " cannot be opened as a directory: " + std::strerror(error)},
          {});
    }
    return;
  }
  auto scan = ScanCacheDir(fd, euid, true);
  auto findings = std::move(scan.findings);
  std::string unverified;
  const auto record = ReadRecord(fd, kCacheSums, euid, true);
  if (!record.present) {
    // Only directories means there is nothing to verify.
    if (std::any_of(scan.tree.begin(), scan.tree.end(),
                    [](const auto& item) { return item.second.type == 'f'; })) {
      unverified = std::string("it is read-only and has no ") + kCacheSums;
    }
  } else if (!record.problem.empty()) {
    findings.push_back(std::string(kCacheSums) + " " + record.problem);
  } else if (const auto recorded = ParseSums(record.text)) {
    const auto changes = CompareToSums(*recorded, scan.tree, fd);
    findings.insert(findings.end(), changes.begin(), changes.end());
  } else {
    findings.push_back(std::string(kCacheSums) + " is not sha256sum output");
  }
  CloseFd(fd);
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count();
  ihs::log::info("[security] cache: checked read-only {} in {} us ({} entries)",
                 dir_.string(), us, scan.tree.size());
  Act(policy, findings, unverified);
}

void CacheGuard::Act(const CachePolicy policy,
                     const std::vector<std::string>& findings,
                     const std::string& unverified) {
  if (findings.empty() && unverified.empty()) {
    return;
  }
  CachePolicy action = policy;
  if (findings.empty()) {
    // No record to compare with: the first run with the check, the last run
    // crashed or was killed, or the image shipped a cache without one.  That is
    // not evidence of tampering, so it never stops the shell -- a crash would
    // otherwise keep it from starting again -- but the cache cannot be vouched
    // for either.
    ihs::log::warn("[security] cache: {} cannot be verified: {}", dir_.string(),
                   unverified);
    if (action == CachePolicy::kExit || action == CachePolicy::kAbort) {
      action = CachePolicy::kPurge;
    }
  } else {
    const bool fatal =
        action == CachePolicy::kExit || action == CachePolicy::kAbort;
    for (const auto& finding : findings) {
      if (fatal) {
        ihs::log::critical("[security] cache: {}", finding);
      } else {
        ihs::log::error("[security] cache: {}", finding);
      }
    }
  }

  switch (action) {
    case CachePolicy::kOff:
    case CachePolicy::kLog:
      return;
    case CachePolicy::kExit:
      ihs::log::critical("[security] exiting");
      std::_Exit(EXIT_FAILURE);
    case CachePolicy::kAbort:
      ihs::log::critical("[security] aborting");
      std::abort();
    case CachePolicy::kPurge:
      if (!read_only_) {
        if (PurgeCacheDir(dir_) && OpenAndLock() && TakeLock(lock_fd_)) {
          ihs::log::warn("[security] cache: purged {}; starting cold",
                         dir_.string());
          record_ = true;
          return;
        }
        ihs::log::error(
            "[security] cache: could not purge {}; running without a "
            "persistent cache",
            dir_.string());
      }
      [[fallthrough]];
    case CachePolicy::kDisable:
      DisableEngineCache();
      record_ = false;
      ihs::log::warn("[security] cache: running without a persistent cache");
      return;
  }
}

void CacheGuard::RecordCleanShutdown() {
  if (!record_ || dir_fd_ < 0) {
    return;
  }
  record_ = false;
  const auto scan = ScanCacheDir(dir_fd_, ::geteuid(), false);
  const std::string text = FormatManifest(scan.tree);
  const int fd =
      ::openat(dir_fd_, kCacheManifestTmp,
               O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  bool ok = fd >= 0 && WriteAll(fd, text) && ::fsync(fd) == 0;
  if (fd >= 0) {
    ::close(fd);
  }
  ok = ok &&
       ::renameat(dir_fd_, kCacheManifestTmp, dir_fd_, kCacheManifest) == 0;
  // The rename has to reach the disk too, or a power cut leaves no manifest.
  ok = ok && ::fsync(dir_fd_) == 0;
  if (!ok) {
    (void)::unlinkat(dir_fd_, kCacheManifestTmp, 0);
    ihs::log::error("[security] cache: could not record {}: {}", dir_.string(),
                    std::strerror(errno));
    return;
  }
  ihs::log::debug("[security] cache: recorded {} ({} entries)", dir_.string(),
                  scan.tree.size());
}

}  // namespace ihs::security
