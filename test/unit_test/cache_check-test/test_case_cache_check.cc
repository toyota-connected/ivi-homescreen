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

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "cache_dir.h"
#include "security/sha256.h"

namespace {

namespace fs = std::filesystem;
using ihs::CacheDir;
using ihs::CacheDirState;
using ihs::security::CacheGuard;
using ihs::security::CachePolicy;
using ihs::security::CacheScan;
using ihs::security::CacheTree;
using ihs::security::CheckPathOwners;
using ihs::security::CompareToManifest;
using ihs::security::CompareToSums;
using ihs::security::FormatManifest;
using ihs::security::kCacheLock;
using ihs::security::kCacheManifest;
using ihs::security::kCacheSums;
using ihs::security::kEngineCacheDir;
using ihs::security::ParseManifest;
using ihs::security::ParseSums;
using ihs::security::PurgeCacheDir;
using ihs::security::ScanCacheDir;
using ihs::security::SecurityConfig;
using ihs::security::Sha256;

bool Contains(const std::vector<std::string>& findings,
              const std::string& text) {
  return std::any_of(findings.begin(), findings.end(),
                     [&text](const std::string& finding) {
                       return finding.find(text) != std::string::npos;
                     });
}

void Write(const fs::path& path, const std::string& text) {
  std::ofstream(path, std::ios::binary) << text;
}

std::string HashOf(const std::string& text) {
  Sha256 hash;
  hash.Update(text.data(), text.size());
  return hash.HexDigest();
}

// A cache root of our own with an engine directory holding two files, the
// way the engine lays it out.
class CacheCheck : public testing::Test {
 protected:
  void SetUp() override {
    root_ = fs::path(testing::TempDir()) /
            ("cache_check." + std::to_string(getpid()) + "." +
             testing::UnitTest::GetInstance()->current_test_info()->name());
    fs::remove_all(root_);
    engine_ = root_ / kEngineCacheDir;
    fs::create_directories(engine_ / "v1/skia");
    fs::permissions(root_, fs::perms::owner_all);
    fs::permissions(engine_, fs::perms::owner_all);
    EngineWrites("binary");
    Write(engine_ / "v1/skia/other", "more");
  }
  void TearDown() override {
    std::error_code ec;
    fs::permissions(engine_, fs::perms::owner_all, ec);
    fs::remove_all(root_, ec);
  }

  [[nodiscard]] CacheDir Root(
      const CacheDirState state = CacheDirState::kWritable) const {
    return CacheDir{root_, state};
  }
  static SecurityConfig With(const CachePolicy policy) {
    SecurityConfig config;
    config.cache_policy = policy;
    return config;
  }
  // One clean run: check at startup, the engine writing @p text if given,
  // record at shutdown.
  void CleanRun(const std::string& text = {},
                const CachePolicy policy = CachePolicy::kPurge) const {
    CacheGuard guard(With(policy), Root());
    if (!text.empty()) {
      EngineWrites(text);
    }
    guard.RecordCleanShutdown();
  }
  // The engine writing its program cache, recreating its directories after a
  // purge.
  void EngineWrites(const std::string& text) const {
    fs::create_directories(engine_ / "v1/skia");
    Write(engine_ / "v1/skia/program", text);
  }
  // What an image recipe ships: sha256sum over the files SetUp wrote.
  void ShipRecord() const {
    Write(engine_ / kCacheSums, HashOf("more") + "  ./v1/skia/other\n" +
                                    HashOf("binary") + "  ./v1/skia/program\n");
  }
  // Runs the check and exits with one of the codes
  // below.  Neither is EXIT_FAILURE, which is how the exit policy ends.
  static constexpr int kCacheUsed = 42;
  static constexpr int kCacheNotUsed = 43;
  [[noreturn]] void CheckAndExit(const CachePolicy policy,
                                 const CacheDirState state) const {
    const CacheGuard guard(With(policy), Root(state));
    std::_Exit(ihs::EngineCacheDisabled() ? kCacheNotUsed : kCacheUsed);
  }
  [[noreturn]] void CheckReadOnlyAndExit(const CachePolicy policy) const {
    CheckAndExit(policy, CacheDirState::kReadOnly);
  }
  [[nodiscard]] std::vector<std::string> CompareToShipped(
      const uint64_t max_bytes = ihs::security::kMaxHashBytes) const {
    std::ifstream in(engine_ / kCacheSums);
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
    const auto sums = ParseSums(text);
    if (!sums) {
      return {"unreadable record"};
    }
    const int fd = open(engine_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    auto findings = CompareToSums(*sums, Scan().tree, fd, max_bytes);
    close(fd);
    return findings;
  }
  [[nodiscard]] CacheScan Scan() const {
    return ScanCacheDir(engine_, geteuid(), false);
  }

  fs::path root_;
  fs::path engine_;
};

TEST_F(CacheCheck, ManifestRoundTrips) {
  const auto scan = Scan();
  EXPECT_TRUE(scan.findings.empty()) << testing::PrintToString(scan.findings);
  // ".", v1, v1/skia and the two files.
  EXPECT_EQ(scan.tree.size(), 5u);
  const auto parsed = ParseManifest(FormatManifest(scan.tree));
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(*parsed, scan.tree);
  EXPECT_TRUE(CompareToManifest(*parsed, scan.tree).empty());
}

TEST_F(CacheCheck, RejectsAManifestItDidNotWrite) {
  EXPECT_FALSE(ParseManifest("").has_value());
  EXPECT_FALSE(ParseManifest("something else\n").has_value());
  EXPECT_FALSE(ParseManifest("ihs-cache-manifest 1\nf 1 2\n").has_value());
  EXPECT_FALSE(
      ParseManifest("ihs-cache-manifest 1\nx 1 2 3 644 0 path\n").has_value());
  // The same path twice.
  EXPECT_FALSE(ParseManifest("ihs-cache-manifest 1\nf 1 2 3 644 0 a\n"
                             "f 1 2 3 644 0 a\n")
                   .has_value());
}

TEST_F(CacheCheck, FlagsChangedAddedAndRemovedFiles) {
  const auto before = Scan().tree;
  // Rewritten with the same size: only ctime (and perhaps the inode) moves.
  EngineWrites("BINARY");
  Write(engine_ / "v1/skia/new", "x");
  fs::remove(engine_ / "v1/skia/other");
  const auto findings = CompareToManifest(before, Scan().tree);
  EXPECT_TRUE(Contains(findings, "changed since the last clean shutdown"));
  EXPECT_TRUE(Contains(findings, "ctime): v1/skia/program"));
  EXPECT_TRUE(
      Contains(findings, "added since the last clean shutdown: v1/skia/new"));
  EXPECT_TRUE(Contains(findings,
                       "removed since the last clean shutdown: v1/skia/other"));
  EXPECT_EQ(findings.size(), 3u) << testing::PrintToString(findings);
}

TEST_F(CacheCheck, LeavesItsOwnFilesOutOfTheWalk) {
  Write(engine_ / kCacheLock, "");
  Write(engine_ / kCacheManifest, "");
  const auto tree = Scan().tree;
  EXPECT_EQ(tree.count(kCacheLock), 0u);
  EXPECT_EQ(tree.count(kCacheManifest), 0u);
}

TEST_F(CacheCheck, RejectsASymlinkedOrGroupWritableCache) {
  // The engine directory itself as a link.
  const auto real = root_ / "real";
  fs::rename(engine_, real);
  fs::create_directory_symlink(real, engine_);
  EXPECT_TRUE(Contains(Scan().findings, "symbolic link"));
  fs::remove(engine_);
  fs::rename(real, engine_);

  // A link inside it.
  fs::create_symlink("/etc/passwd", engine_ / "v1/skia/link");
  EXPECT_TRUE(Contains(Scan().findings, "symbolic link: v1/skia/link"));
  fs::remove(engine_ / "v1/skia/link");

  // Group-writable, and reachable by the group.
  fs::permissions(engine_, fs::perms::owner_all | fs::perms::group_all);
  EXPECT_TRUE(Contains(Scan().findings, "others can write: ."));
}

TEST_F(CacheCheck, IgnoresWritableEntriesOthersCannotReach) {
  // 0700 closes off everything below it.
  fs::permissions(engine_ / "v1/skia/program",
                  fs::perms::owner_read | fs::perms::owner_write |
                      fs::perms::group_write | fs::perms::others_write);
  EXPECT_TRUE(Scan().findings.empty())
      << testing::PrintToString(Scan().findings);
  fs::permissions(engine_, fs::perms::owner_all | fs::perms::group_exec |
                               fs::perms::others_exec);
  fs::permissions(engine_ / "v1", fs::perms::owner_all | fs::perms::group_exec |
                                      fs::perms::others_exec);
  fs::permissions(engine_ / "v1/skia", fs::perms::owner_all |
                                           fs::perms::group_exec |
                                           fs::perms::others_exec);
  EXPECT_TRUE(Contains(Scan().findings, "others can write: v1/skia/program"));
}

TEST_F(CacheCheck, ChecksTheOwner) {
  // Nobody but root can give away a file, so check the other side: the files
  // are not root's, and allow_root does not change that they are ours.
  if (geteuid() == 0) {
    GTEST_SKIP() << "files root creates are root's";
  }
  EXPECT_TRUE(Contains(ScanCacheDir(engine_, geteuid() + 1, false).findings,
                       "owned by uid " + std::to_string(geteuid())));
  EXPECT_TRUE(ScanCacheDir(engine_, geteuid(), true).findings.empty());
}

TEST_F(CacheCheck, PurgeKeepsOnlyTheLockAndClosesTheDirectory) {
  Write(engine_ / kCacheLock, "");
  fs::permissions(engine_, fs::perms::owner_all | fs::perms::group_all);
  ASSERT_TRUE(PurgeCacheDir(engine_));
  std::vector<std::string> left;
  for (const auto& entry : fs::directory_iterator(engine_)) {
    left.push_back(entry.path().filename().string());
  }
  EXPECT_EQ(left, std::vector<std::string>{kCacheLock});
  struct stat st{};
  ASSERT_EQ(stat(engine_.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 07777, 0700u);
}

TEST_F(CacheCheck, PurgeReplacesALinkWithoutFollowingIt) {
  const auto real = root_ / "real";
  fs::rename(engine_, real);
  fs::create_directory_symlink(real, engine_);
  ASSERT_TRUE(PurgeCacheDir(engine_));
  EXPECT_FALSE(fs::is_symlink(engine_));
  EXPECT_TRUE(fs::is_directory(engine_));
  // What the link pointed to is untouched.
  EXPECT_TRUE(fs::exists(real / "v1/skia/program"));
}

TEST_F(CacheCheck, CleanRunsLeaveTheCacheAlone) {
  CleanRun("binary");  // unverified, so purged; then the engine writes
  EXPECT_TRUE(fs::exists(engine_ / kCacheManifest));
  CleanRun();
  EXPECT_TRUE(fs::exists(engine_ / "v1/skia/program"));
  EXPECT_FALSE(ihs::EngineCacheDisabled());
}

TEST_F(CacheCheck, AFirstRunOrACrashPurgesButNeverStops) {
  // Exit is the policy, but with no record of a clean shutdown there is no
  // evidence of tampering: purge, do not refuse to start.
  {
    CacheGuard guard(With(CachePolicy::kExit), Root());
    // No RecordCleanShutdown: the run "crashed".
  }
  EXPECT_FALSE(fs::exists(engine_ / "v1"));
  EXPECT_FALSE(fs::exists(engine_ / kCacheManifest));
}

TEST_F(CacheCheck, PurgePolicyPurgesATamperedCache) {
  CleanRun("binary");
  CleanRun();
  EngineWrites("tamper");
  {
    CacheGuard guard(With(CachePolicy::kPurge), Root());
    EXPECT_FALSE(fs::exists(engine_ / "v1"));
    // Purged, the shell runs and records the cache it rebuilt.
    Write(engine_ / "rebuilt", "x");
    guard.RecordCleanShutdown();
  }
  const auto manifest = engine_ / kCacheManifest;
  ASSERT_TRUE(fs::exists(manifest));
  std::ifstream in(manifest);
  const std::string text((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
  EXPECT_NE(text.find(" rebuilt\n"), std::string::npos) << text;
}

TEST_F(CacheCheck, LogPolicyKeepsTheCache) {
  CleanRun("binary");
  CleanRun({}, CachePolicy::kLog);
  EngineWrites("tamper");
  CacheGuard guard(With(CachePolicy::kLog), Root());
  EXPECT_TRUE(fs::exists(engine_ / "v1/skia/program"));
}

TEST_F(CacheCheck, ASecondShellLeavesALockedCacheAlone) {
  CleanRun("binary");
  CleanRun();
  CacheGuard first(With(CachePolicy::kPurge), Root());
  EngineWrites("written while running");
  {
    // log: told, and uses the cache anyway.
    CacheGuard second(With(CachePolicy::kLog), Root());
    second.RecordCleanShutdown();  // not its cache: records nothing
  }
  EXPECT_TRUE(fs::exists(engine_ / "v1/skia/program"));
  EXPECT_FALSE(fs::exists(engine_ / kCacheManifest));
  EXPECT_FALSE(ihs::EngineCacheDisabled());
}

TEST(Sha256, MatchesThePublishedVectors) {
  EXPECT_EQ(HashOf(""),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(HashOf("abc"),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(HashOf("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  EXPECT_EQ(HashOf(std::string(1000000, 'a')),
            "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(Sha256, DoesNotDependOnHowTheInputIsSplit) {
  const std::string text(300, 'x');
  const auto whole = HashOf(text);
  for (const size_t step : {1u, 7u, 63u, 64u, 65u, 128u}) {
    Sha256 hash;
    for (size_t i = 0; i < text.size(); i += step) {
      hash.Update(text.data() + i, std::min(step, text.size() - i));
    }
    EXPECT_EQ(hash.HexDigest(), whole) << step;
  }
}

TEST(CacheSums, ReadsWhatSha256sumPrints) {
  const std::string hex = HashOf("x");
  const auto sums =
      ParseSums(hex + "  ./a/b\n" + hex + " *c\n" + hex + "  with space\n");
  ASSERT_TRUE(sums.has_value());
  EXPECT_EQ(sums->size(), 3u);
  EXPECT_EQ(sums->count("a/b"), 1u);
  EXPECT_EQ(sums->count("c"), 1u);
  EXPECT_EQ(sums->count("with space"), 1u);

  EXPECT_FALSE(ParseSums("?").has_value());
  EXPECT_FALSE(ParseSums(hex + "\n").has_value());
  EXPECT_FALSE(ParseSums(hex.substr(1) + "  a\n").has_value());
  EXPECT_FALSE(ParseSums(hex + "0  a\n").has_value());
  EXPECT_FALSE(ParseSums(hex + "  a\n" + hex + "  ./a\n").has_value());
  // sha256sum marks a name it had to escape with a leading backslash.
  EXPECT_FALSE(ParseSums("\\" + hex + "  a\\nb\n").has_value());
}

TEST_F(CacheCheck, FlagsFilesThatDifferFromTheShippedRecord) {
  ShipRecord();
  EXPECT_TRUE(CompareToShipped().empty());
  EngineWrites("BINARY");  // the same size
  Write(engine_ / "v1/skia/new", "x");
  fs::remove(engine_ / "v1/skia/other");
  const auto findings = CompareToShipped();
  EXPECT_TRUE(
      Contains(findings, "does not match the shipped record: v1/skia/program"));
  EXPECT_TRUE(Contains(findings, "not in the shipped record: v1/skia/new"));
  EXPECT_TRUE(
      Contains(findings, "in the shipped record but missing: v1/skia/other"));
  EXPECT_EQ(findings.size(), 3u) << testing::PrintToString(findings);
}

TEST_F(CacheCheck, ACacheOverTheLimitIsOneFindingAndIsNotRead) {
  ShipRecord();
  // "binary" and "more".
  EXPECT_TRUE(CompareToShipped(10).empty());
  EngineWrites("BINARY");  // would not match, had it been hashed
  const auto findings = CompareToShipped(9);
  ASSERT_EQ(findings.size(), 1u) << testing::PrintToString(findings);
  EXPECT_EQ(findings[0], "too large to check: 10 bytes, and the limit is 9");
}

TEST_F(CacheCheck, SaysWhyAFileCannotBeRead) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "root can read anything";
  }
  ShipRecord();
  fs::permissions(engine_ / "v1/skia/program", fs::perms::none);
  EXPECT_EQ(CompareToShipped(),
            std::vector<std::string>{
                "cannot be read (Permission denied): v1/skia/program"});
}

TEST_F(CacheCheck, AReadOnlyCacheThatMatchesItsRecordIsUsed) {
  ShipRecord();
  fs::permissions(engine_, fs::perms::owner_read | fs::perms::owner_exec);
  {
    CacheGuard guard(With(CachePolicy::kExit), Root(CacheDirState::kReadOnly));
    guard.RecordCleanShutdown();
  }
  EXPECT_FALSE(fs::exists(engine_ / kCacheLock));
  EXPECT_FALSE(fs::exists(engine_ / kCacheManifest));
  EXPECT_TRUE(fs::exists(engine_ / "v1/skia/program"));
  EXPECT_FALSE(ihs::EngineCacheDisabled());
}

TEST_F(CacheCheck, AnEmptyReadOnlyCacheNeedsNoRecord) {
  fs::remove_all(engine_ / "v1");
  const CacheGuard guard(With(CachePolicy::kExit),
                         Root(CacheDirState::kReadOnly));
  EXPECT_FALSE(ihs::EngineCacheDisabled());
}

TEST_F(CacheCheck, OffDoesNotTouchAnything) {
  CacheGuard guard(With(CachePolicy::kOff), Root());
  guard.RecordCleanShutdown();
  EXPECT_FALSE(fs::exists(engine_ / kCacheLock));
  EXPECT_FALSE(fs::exists(engine_ / kCacheManifest));
}

using CacheCheckDeathTest = CacheCheck;

TEST_F(CacheCheckDeathTest, ExitPolicyExitsOnATamperedCache) {
  CleanRun("binary");
  CleanRun();
  EngineWrites("tamper");
  EXPECT_EXIT(CacheGuard(With(CachePolicy::kExit), Root()),
              testing::ExitedWithCode(EXIT_FAILURE), "");
}

TEST_F(CacheCheckDeathTest, AbortPolicyAbortsOnATamperedCache) {
  CleanRun("binary");
  CleanRun();
  EngineWrites("tamper");
  EXPECT_EXIT(CacheGuard(With(CachePolicy::kAbort), Root()),
              testing::KilledBySignal(SIGABRT), "");
}

// The disable flag lasts for the life of the process, as it does in the
// shell, so these look at it in a child of their own.

TEST_F(CacheCheckDeathTest, ASecondShellCannotVouchForTheCache) {
  CleanRun("binary");
  CacheGuard first(With(CachePolicy::kPurge), Root());
  EXPECT_EXIT(
      {
        {
          CacheGuard second(With(CachePolicy::kPurge), Root());
        }
        std::_Exit(ihs::EngineCacheDisabled() ? 0 : 1);
      },
      testing::ExitedWithCode(0), "");
  EXPECT_TRUE(fs::exists(engine_ / "v1/skia/program"));
}

TEST_F(CacheCheckDeathTest, DisablePolicyTakesTheCacheFromTheEngine) {
  CleanRun("binary");
  CleanRun();
  EngineWrites("tamper");
  EXPECT_EXIT(
      {
        {
          CacheGuard guard(With(CachePolicy::kDisable), Root());
          // The cache was not used: nothing to record.
          guard.RecordCleanShutdown();
        }
        std::_Exit(ihs::EngineCacheDisabled() ? 0 : 1);
      },
      testing::ExitedWithCode(0), "");
  EXPECT_FALSE(fs::exists(engine_ / kCacheManifest));
  EXPECT_TRUE(fs::exists(engine_ / "v1/skia/program"));
}

TEST_F(CacheCheck, APathOnlyWeAndRootCanChangeIsFine) {
  EXPECT_TRUE(CheckPathOwners(root_, geteuid()).empty());
  EXPECT_TRUE(CheckPathOwners(root_ / "", geteuid()).empty());
  EXPECT_TRUE(CheckPathOwners("/", geteuid()).empty());
}

TEST_F(CacheCheck, ReportsADirectoryOnThePathOthersCanWrite) {
  fs::create_directories(root_ / "open/mine");
  fs::permissions(root_ / "open", fs::perms::all);
  const auto findings = CheckPathOwners(root_ / "open/mine", geteuid());
  ASSERT_EQ(findings.size(), 1u) << testing::PrintToString(findings);
  EXPECT_TRUE(
      Contains(findings, "others can write " + (root_ / "open").string()));

  // The root itself, and with only the group bit.
  fs::permissions(root_ / "open", fs::perms::owner_all | fs::perms::group_all);
  EXPECT_EQ(CheckPathOwners(root_ / "open", geteuid()).size(), 1u);

  // Like /tmp: others cannot rename what is ours.
  fs::permissions(root_ / "open", fs::perms::all | fs::perms::sticky_bit);
  EXPECT_TRUE(CheckPathOwners(root_ / "open/mine", geteuid()).empty());
}

TEST_F(CacheCheck, ReportsADirectoryOnThePathOfAnotherUser) {
  // To another user, everything here of ours is a stranger's.
  if (geteuid() == 0) {
    GTEST_SKIP() << "root may own any of it";
  }
  EXPECT_TRUE(Contains(
      CheckPathOwners(root_, geteuid() + 1),
      root_.string() + " is owned by uid " + std::to_string(geteuid())));
}

TEST_F(CacheCheck, ChecksWhereALinkOnThePathLeads) {
  fs::create_directories(root_ / "open/mine");
  fs::create_directories(root_ / "shut");
  // Relative, with "..", and absolute.
  fs::create_symlink("../open", root_ / "shut/rel");
  fs::create_symlink(root_ / "open", root_ / "abs");
  EXPECT_TRUE(CheckPathOwners(root_ / "shut/rel/mine", geteuid()).empty());
  EXPECT_TRUE(CheckPathOwners(root_ / "abs/mine", geteuid()).empty());
  fs::permissions(root_ / "open", fs::perms::all);
  EXPECT_EQ(CheckPathOwners(root_ / "shut/rel/mine", geteuid()).size(), 1u);
  EXPECT_EQ(CheckPathOwners(root_ / "abs/mine", geteuid()).size(), 1u);

  fs::create_symlink("loop", root_ / "loop");
  EXPECT_TRUE(
      Contains(CheckPathOwners(root_ / "loop", geteuid()), "cannot follow"));
  EXPECT_TRUE(
      Contains(CheckPathOwners(root_ / "absent", geteuid()), "cannot check"));
  EXPECT_TRUE(Contains(CheckPathOwners("relative", geteuid()), "absolute"));
}

TEST_F(CacheCheckDeathTest, ACacheOthersCouldReplaceIsNotUsedOrPurged) {
  CleanRun("binary");
  fs::permissions(root_, fs::perms::all);
  for (const auto state :
       {CacheDirState::kWritable, CacheDirState::kReadOnly}) {
    for (const auto policy : {CachePolicy::kPurge, CachePolicy::kDisable}) {
      EXPECT_EXIT(CheckAndExit(policy, state),
                  testing::ExitedWithCode(kCacheNotUsed), "")
          << ihs::security::CachePolicyName(policy);
    }
    EXPECT_EXIT(CheckAndExit(CachePolicy::kExit, state),
                testing::ExitedWithCode(EXIT_FAILURE), "");
    EXPECT_EXIT(CheckAndExit(CachePolicy::kAbort, state),
                testing::KilledBySignal(SIGABRT), "");
  }
  // Neither the cache nor its record was touched.
  EXPECT_TRUE(fs::exists(engine_ / "v1/skia/program"));
  EXPECT_TRUE(fs::exists(engine_ / kCacheManifest));
  EXPECT_EXIT(CheckAndExit(CachePolicy::kLog, CacheDirState::kWritable),
              testing::ExitedWithCode(kCacheUsed), "");
}

TEST_F(CacheCheckDeathTest, AReadOnlyCacheWithoutARecordIsNotUsed) {
  // Unverified, not tampered: exit and abort do not stop the shell.
  for (const auto policy : {CachePolicy::kPurge, CachePolicy::kDisable,
                            CachePolicy::kExit, CachePolicy::kAbort}) {
    EXPECT_EXIT(CheckReadOnlyAndExit(policy),
                testing::ExitedWithCode(kCacheNotUsed), "")
        << ihs::security::CachePolicyName(policy);
  }
  EXPECT_EXIT(CheckReadOnlyAndExit(CachePolicy::kLog),
              testing::ExitedWithCode(kCacheUsed), "");
  EXPECT_TRUE(fs::exists(engine_ / "v1/skia/program"));
}

TEST_F(CacheCheckDeathTest, ATamperedReadOnlyCacheIsNotUsedOrPurged) {
  ShipRecord();
  EXPECT_EXIT(CheckReadOnlyAndExit(CachePolicy::kExit),
              testing::ExitedWithCode(kCacheUsed), "");
  EngineWrites("tamper");
  EXPECT_EXIT(CheckReadOnlyAndExit(CachePolicy::kPurge),
              testing::ExitedWithCode(kCacheNotUsed), "");
  EXPECT_TRUE(fs::exists(engine_ / "v1/skia/program"));
  EXPECT_EXIT(CheckReadOnlyAndExit(CachePolicy::kExit),
              testing::ExitedWithCode(EXIT_FAILURE), "");
  EXPECT_EXIT(CheckReadOnlyAndExit(CachePolicy::kAbort),
              testing::KilledBySignal(SIGABRT), "");
}

TEST_F(CacheCheckDeathTest, ARecordThatCannotBeTrustedIsAFinding) {
  // Each is a finding, so exit stops; a missing record would not.
  const auto record = engine_ / kCacheSums;
  ShipRecord();
  fs::permissions(record, fs::perms::owner_read | fs::perms::owner_write |
                              fs::perms::others_write);
  EXPECT_EXIT(CheckReadOnlyAndExit(CachePolicy::kExit),
              testing::ExitedWithCode(EXIT_FAILURE), "");

  // A link, even to a good record.
  fs::permissions(record, fs::perms::owner_read | fs::perms::owner_write);
  fs::rename(record, root_ / "sums");
  fs::create_symlink(root_ / "sums", record);
  EXPECT_EXIT(CheckReadOnlyAndExit(CachePolicy::kExit),
              testing::ExitedWithCode(EXIT_FAILURE), "");

  // A FIFO must not hang the open.
  fs::remove(record);
  ASSERT_EQ(mkfifo(record.c_str(), 0600), 0);
  EXPECT_EXIT(CheckReadOnlyAndExit(CachePolicy::kExit),
              testing::ExitedWithCode(EXIT_FAILURE), "");

  fs::remove(record);
  Write(record, "not a record\n");
  EXPECT_EXIT(CheckReadOnlyAndExit(CachePolicy::kExit),
              testing::ExitedWithCode(EXIT_FAILURE), "");
}

}  // namespace
