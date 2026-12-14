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

#include "security/security_config.h"

#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

namespace fs = std::filesystem;
using ihs::security::IsRootOnly;
using ihs::security::IsTrustedConfigFile;
using ihs::security::LoadSecurityConfig;
using ihs::security::Policy;
using ihs::security::SecurityConfig;
using ihs::security::Stricter;

// A config file under the test's temp dir, removed again on destruction.
class TomlFile {
 public:
  TomlFile(const std::string& name, const std::string& text)
      : path_(fs::path(testing::TempDir()) /
              (name + "." + std::to_string(getpid()) + ".toml")) {
    std::ofstream(path_) << text;
  }
  ~TomlFile() {
    std::error_code ec;
    fs::remove(path_, ec);
  }
  TomlFile(const TomlFile&) = delete;
  TomlFile& operator=(const TomlFile&) = delete;

  [[nodiscard]] std::string path() const { return path_.string(); }

 private:
  fs::path path_;
};

bool AlwaysTrusted(const std::string& /*path*/) {
  return true;
}

SecurityConfig Floor(const Policy tracer,
                     const Policy preload,
                     const uint32_t interval_ms = 0,
                     const bool deny_attach = false) {
  SecurityConfig floor;
  floor.tracer_policy = tracer;
  floor.preload_policy = preload;
  floor.tracer_check_interval_ms = interval_ms;
  floor.deny_attach = deny_attach;
  return floor;
}

TEST(SecurityConfig, OrdersPolicies) {
  EXPECT_EQ(Stricter(Policy::kOff, Policy::kLog), Policy::kLog);
  EXPECT_EQ(Stricter(Policy::kExit, Policy::kLog), Policy::kExit);
  EXPECT_EQ(Stricter(Policy::kAbort, Policy::kExit), Policy::kAbort);
  EXPECT_EQ(Stricter(Policy::kOff, Policy::kOff), Policy::kOff);
}

TEST(SecurityConfig, DefaultBuildHasNoFloor) {
  // The unit-test builds leave the SECURITY_* cache options at their
  // defaults.
  const auto floor = ihs::security::BuildFloor();
  EXPECT_EQ(floor.tracer_policy, Policy::kOff);
  EXPECT_EQ(floor.preload_policy, Policy::kOff);
  EXPECT_EQ(floor.cache_policy, ihs::security::CachePolicy::kOff);
  EXPECT_EQ(floor.tracer_check_interval_ms, 0u);
  EXPECT_FALSE(floor.deny_attach);
}

TEST(SecurityConfig, ParsesAndOrdersCachePolicies) {
  using ihs::security::CachePolicy;
  using ihs::security::CachePolicyName;
  using ihs::security::ParseCachePolicy;
  for (const char* name : {"off", "log", "purge", "disable", "exit", "abort"}) {
    const auto policy = ParseCachePolicy(name);
    ASSERT_TRUE(policy.has_value()) << name;
    EXPECT_STREQ(CachePolicyName(*policy), name);
  }
  EXPECT_FALSE(ParseCachePolicy("delete").has_value());
  EXPECT_EQ(Stricter(CachePolicy::kPurge, CachePolicy::kLog),
            CachePolicy::kPurge);
  EXPECT_EQ(Stricter(CachePolicy::kPurge, CachePolicy::kDisable),
            CachePolicy::kDisable);
  EXPECT_EQ(Stricter(CachePolicy::kExit, CachePolicy::kDisable),
            CachePolicy::kExit);
}

TEST(SecurityConfig, CachePolicyHonorsTheFloor) {
  using ihs::security::CachePolicy;
  SecurityConfig floor;
  floor.cache_policy = CachePolicy::kPurge;
  const TomlFile lower("cache_lower", "[security]\ncache_policy = \"log\"\n");
  EXPECT_EQ(LoadSecurityConfig(lower.path(), floor).cache_policy,
            CachePolicy::kPurge);
  const TomlFile raise("cache_raise",
                       "[security]\ncache_policy = \"disable\"\n");
  EXPECT_EQ(LoadSecurityConfig(raise.path(), floor).cache_policy,
            CachePolicy::kDisable);
  const TomlFile bad("cache_bad", "[security]\ncache_policy = \"delete\"\n");
  EXPECT_EQ(LoadSecurityConfig(bad.path(), floor).cache_policy,
            CachePolicy::kPurge);
}

TEST(SecurityConfig, ConfigMayRaiseThePolicies) {
  const TomlFile file("raise", R"([security]
tracer_policy = "abort"
preload_policy = "exit"
)");
  const auto config =
      LoadSecurityConfig(file.path(), Floor(Policy::kLog, Policy::kLog));
  EXPECT_EQ(config.tracer_policy, Policy::kAbort);
  EXPECT_EQ(config.preload_policy, Policy::kExit);
}

TEST(SecurityConfig, ConfigMayNotLowerThePolicies) {
  const TomlFile file("lower", R"([security]
tracer_policy = "off"
preload_policy = "log"
deny_attach = false
tracer_check_interval_ms = 0
)");
  const auto config = LoadSecurityConfig(
      file.path(), Floor(Policy::kExit, Policy::kAbort, 500, true));
  EXPECT_EQ(config.tracer_policy, Policy::kExit);
  EXPECT_EQ(config.preload_policy, Policy::kAbort);
  EXPECT_EQ(config.tracer_check_interval_ms, 500u);
  EXPECT_TRUE(config.deny_attach);
}

TEST(SecurityConfig, ConfigMayOnlyShortenTheInterval) {
  const auto floor = Floor(Policy::kLog, Policy::kOff, 1000);
  const TomlFile shorter("shorter",
                         "[security]\ntracer_check_interval_ms = 200\n");
  EXPECT_EQ(LoadSecurityConfig(shorter.path(), floor).tracer_check_interval_ms,
            200u);
  const TomlFile longer("longer",
                        "[security]\ntracer_check_interval_ms = 5000\n");
  EXPECT_EQ(LoadSecurityConfig(longer.path(), floor).tracer_check_interval_ms,
            1000u);
}

TEST(SecurityConfig, KeepsTheFloorWhenTheConfigIsMissingOrBroken) {
  const auto floor = Floor(Policy::kExit, Policy::kExit, 300, true);
  const TomlFile broken("broken", "[security\ntracer_policy = \"off\"\n");
  const TomlFile bad_value("bad", "[security]\ntracer_policy = \"kill\"\n");
  for (const auto& path : {std::string(), std::string("/nonexistent.toml"),
                           broken.path(), bad_value.path()}) {
    const auto config = LoadSecurityConfig(path, floor);
    EXPECT_EQ(config.tracer_policy, Policy::kExit) << path;
    EXPECT_EQ(config.preload_policy, Policy::kExit) << path;
    EXPECT_EQ(config.tracer_check_interval_ms, 300u) << path;
    EXPECT_TRUE(config.deny_attach) << path;
  }
}

TEST(SecurityConfig, RootOnlyMeansRootOwnedAndNotGroupOrOtherWritable) {
  EXPECT_TRUE(IsRootOnly(0, S_IFDIR | 0755));
  EXPECT_TRUE(IsRootOnly(0, S_IFREG | 0644));
  EXPECT_FALSE(IsRootOnly(0, S_IFDIR | 0775));
  EXPECT_FALSE(IsRootOnly(0, S_IFDIR | 01777));  // /tmp
  EXPECT_FALSE(IsRootOnly(1000, S_IFREG | 0644));
}

TEST(SecurityConfig, AUserOwnedConfigIsNotTrusted) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "a file root writes is root-owned";
  }
  const TomlFile file("mine", "[security]\n");
  EXPECT_FALSE(IsTrustedConfigFile(file.path()));
  EXPECT_FALSE(IsTrustedConfigFile("/nonexistent.toml"));
}

TEST(SecurityConfig, TrustedDirsNeedATrustedConfigFile) {
  const TomlFile file("dirs", R"([security]
preload_trusted_dirs = ["/usr/lib"]
)");
  // Default trust check: a user-owned temp file widens nothing.
  if (geteuid() != 0) {
    EXPECT_TRUE(LoadSecurityConfig(file.path()).preload_trusted_dirs.empty());
  }
  const auto config =
      LoadSecurityConfig(file.path(), SecurityConfig{}, AlwaysTrusted);
  EXPECT_EQ(config.preload_trusted_dirs,
            std::vector<std::string>{fs::canonical("/usr/lib").string()});
}

TEST(SecurityConfig, TrustedDirsMustBeRootOnlyDirectories) {
  const auto mine =
      fs::path(testing::TempDir()) / ("mine." + std::to_string(getpid()));
  fs::create_directories(mine);
  const TomlFile file("baddirs", R"([security]
preload_trusted_dirs = ["/", "/tmp", "relative/lib", "", "/nonexistent",
                        ")" + mine.string() +
                                     R"(", "/usr/lib"]
)");
  const auto config =
      LoadSecurityConfig(file.path(), SecurityConfig{}, AlwaysTrusted);
  fs::remove_all(mine);
  // Only /usr/lib survives: / is everything, /tmp is writable by others, a
  // relative or empty path or a missing one cannot be checked, and a
  // directory this user owns is not root's.
  const std::vector<std::string> expected = {
      fs::canonical("/usr/lib").string()};
  if (geteuid() != 0) {
    EXPECT_EQ(config.preload_trusted_dirs, expected);
  }
}

}  // namespace
