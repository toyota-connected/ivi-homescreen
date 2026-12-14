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

#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

namespace fs = std::filesystem;
using ihs::security::CheckPreloads;
using ihs::security::CurrentPreloadState;
using ihs::security::FindPreloads;
using ihs::security::IsSafeDir;
using ihs::security::LoadSecurityConfig;
using ihs::security::NamesAPreload;
using ihs::security::Policy;
using ihs::security::PreloadState;
using ihs::security::SecurityConfig;
using ihs::security::TrustedDirs;

// A fresh directory under the test's temp dir, mode 0700.
class TempDir {
 public:
  explicit TempDir(const std::string& name)
      : path_(fs::path(testing::TempDir()) /
              (name + "." + std::to_string(getpid()))) {
    fs::remove_all(path_);
    fs::create_directories(path_);
    fs::permissions(path_, fs::perms::owner_all, fs::perm_options::replace);
    path_ = fs::canonical(path_);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const fs::path& path() const { return path_; }

 private:
  fs::path path_;
};

// Copies the probe library into @p dir and returns its path.
std::string CopyProbe(const fs::path& dir) {
  const auto to = dir / "libpreload_probe.so";
  fs::copy_file(PRELOAD_PROBE_PATH, to, fs::copy_options::overwrite_existing);
  return to.string();
}

bool Contains(const std::vector<std::string>& findings,
              const std::string& text) {
  return std::any_of(findings.begin(), findings.end(),
                     [&text](const std::string& finding) {
                       return finding.find(text) != std::string::npos;
                     });
}

TEST(PreloadCheck, ReadsLdSoPreload) {
  EXPECT_FALSE(NamesAPreload(""));
  EXPECT_FALSE(NamesAPreload("\n \n\t\n"));
  EXPECT_FALSE(NamesAPreload("# nothing here\n  # nor here\n"));
  EXPECT_TRUE(NamesAPreload("/usr/lib/libevil.so\n"));
  EXPECT_TRUE(NamesAPreload("# a comment\n  libevil.so"));
  EXPECT_TRUE(NamesAPreload(":/usr/lib/libevil.so"));
}

TEST(PreloadCheck, ReportsTheLoaderVariables) {
  PreloadState state;
  EXPECT_TRUE(FindPreloads(state, {}).empty());

  state.ld_preload = "";  // set but empty loads nothing
  state.ld_audit = "";
  EXPECT_TRUE(FindPreloads(state, {}).empty());

  state.ld_preload = "/tmp/libevil.so";
  state.ld_audit = "/tmp/libaudit.so";
  state.ld_so_preload = "/usr/lib/libother.so\n";
  const auto findings = FindPreloads(state, {});
  EXPECT_TRUE(Contains(findings, "LD_PRELOAD is set: /tmp/libevil.so"));
  EXPECT_TRUE(Contains(findings, "LD_AUDIT is set: /tmp/libaudit.so"));
  EXPECT_TRUE(Contains(findings, "/etc/ld.so.preload"));
}

TEST(PreloadCheck, JudgesLoadedObjectsByDirectory) {
  const TempDir root("preload-root");
  const auto trusted = root.path() / "lib";
  const auto sibling = root.path() / "libevil";  // shares a prefix only
  fs::create_directories(trusted / "dri");
  fs::create_directories(sibling);
  const auto in_trusted = CopyProbe(trusted);
  const auto in_subdir = CopyProbe(trusted / "dri");
  const auto in_sibling = CopyProbe(sibling);

  PreloadState state;
  state.loaded = {in_trusted, in_subdir, in_sibling};
  const auto findings = FindPreloads(state, {trusted.string()});
  ASSERT_EQ(findings.size(), 1u) << ::testing::PrintToString(findings);
  EXPECT_TRUE(Contains(findings, "untrusted directory: " + in_sibling));
}

TEST(PreloadCheck, ResolvesSymlinksBeforeJudging) {
  const TempDir root("preload-link");
  const auto trusted = root.path() / "lib";
  const auto elsewhere = root.path() / "elsewhere";
  fs::create_directories(trusted);
  fs::create_directories(elsewhere);
  const auto real = CopyProbe(elsewhere);
  // A link inside the trusted dir to a library outside it is not trusted.
  fs::create_symlink(real, trusted / "libhop.so");

  PreloadState state;
  state.loaded = {(trusted / "libhop.so").string()};
  const auto findings = FindPreloads(state, {trusted.string()});
  EXPECT_TRUE(Contains(findings, "untrusted directory: " + real))
      << ::testing::PrintToString(findings);
}

TEST(PreloadCheck, RejectsADirectoryOthersCanWrite) {
  const TempDir root("preload-open");
  const auto trusted = root.path() / "lib";
  fs::create_directories(trusted);
  const auto probe = CopyProbe(trusted);
  EXPECT_TRUE(IsSafeDir(trusted.string()));
  fs::permissions(trusted, fs::perms::others_write, fs::perm_options::add);
  EXPECT_FALSE(IsSafeDir(trusted.string()));

  PreloadState state;
  state.loaded = {probe};
  EXPECT_TRUE(Contains(FindPreloads(state, {trusted.string()}),
                       "directory others can write: " + probe));
}

TEST(PreloadCheck, ReportsAnObjectThatCannotBeResolved) {
  PreloadState state;
  state.loaded = {"/nonexistent/libgone.so"};
  EXPECT_TRUE(Contains(FindPreloads(state, {"/"}), "cannot be resolved"));
}

TEST(PreloadCheck, TrustsSystemDirsAndBundleLib) {
  const TempDir bundle("preload-bundle");
  fs::create_directories(bundle.path() / "lib");
  const auto dirs = TrustedDirs({bundle.path().string()}, {"/nonexistent"});
  const auto has = [&dirs](const std::string& dir) {
    return std::find(dirs.begin(), dirs.end(), dir) != dirs.end();
  };
  EXPECT_TRUE(has(fs::canonical("/usr/lib").string()));
  EXPECT_TRUE(has((bundle.path() / "lib").string()));
  EXPECT_TRUE(has(fs::canonical("/proc/self/exe").parent_path().string()));
  EXPECT_FALSE(has("/nonexistent"));
}

TEST(PreloadCheck, SystemLibrariesAreNotFlagged) {
  // Whatever the test links from the system (libc, libstdc++, libm) is under
  // a system lib dir.  Its other libraries live in the build tree, so judge
  // only the system ones.
  auto state = CurrentPreloadState("/nonexistent");
  ASSERT_FALSE(state.loaded.empty());
  state.ld_preload.reset();
  state.ld_audit.reset();
  std::vector<std::string> system;
  for (const auto& object : state.loaded) {
    if (object.rfind("/usr/", 0) == 0 || object.rfind("/lib", 0) == 0) {
      system.push_back(object);
    }
  }
  ASSERT_FALSE(system.empty());
  state.loaded = system;
  const auto findings = FindPreloads(state, TrustedDirs({}, {}));
  EXPECT_TRUE(findings.empty()) << ::testing::PrintToString(findings);
}

TEST(PreloadCheck, SeesALibraryOpenedFromAnUntrustedDir) {
  const TempDir dir("preload-dlopen");
  const auto probe = CopyProbe(dir.path());
  void* handle = dlopen(probe.c_str(), RTLD_NOW | RTLD_LOCAL);
  ASSERT_NE(handle, nullptr) << dlerror();
  const auto state = CurrentPreloadState("/nonexistent");
  const auto findings = FindPreloads(state, TrustedDirs({}, {}));
  EXPECT_TRUE(Contains(findings, "untrusted directory: " + probe))
      << ::testing::PrintToString(findings);
  dlclose(handle);
}

TEST(PreloadCheck, LoadsItsKeys) {
  const auto path = fs::path(testing::TempDir()) /
                    ("preload-" + std::to_string(getpid()) + ".toml");
  std::ofstream(path) << R"([security]
preload_policy = "abort"
preload_trusted_dirs = ["/opt/vendor/lib", "relative/lib", "", "/app/lib"]
)";
  const auto config = LoadSecurityConfig(path.string());
  fs::remove(path);
  EXPECT_EQ(config.preload_policy, Policy::kAbort);
  // Only absolute paths are kept.
  EXPECT_EQ(config.preload_trusted_dirs,
            (std::vector<std::string>{"/opt/vendor/lib", "/app/lib"}));
}

TEST(PreloadCheck, OffDoesNotLook) {
  SecurityConfig config;  // preload_policy off
  EXPECT_FALSE(CheckPreloads(config, {}, "test"));
}

class PreloadCheckDeathTest : public testing::Test {
 protected:
  void SetUp() override {
#if defined(__SANITIZE_ADDRESS__)
    GTEST_SKIP() << "ASan must be first in the library list";
#endif
    // threadsafe re-executes the test binary, so the child starts with the
    // environment set below and the loader injects the probe into it.
    GTEST_FLAG_SET(death_test_style, "threadsafe");
  }
  void TearDown() override { unsetenv("LD_PRELOAD"); }
};

TEST_F(PreloadCheckDeathTest, ExitPolicyExitsOnLdPreload) {
  // Straight from the build tree: a temp copy would be made again, and left
  // behind, by the re-executed child.
  setenv("LD_PRELOAD", PRELOAD_PROBE_PATH, 1);
  EXPECT_EXIT(
      {
        // The probe must really be in this process, not just named.
        if (dlsym(RTLD_DEFAULT, "ihs_preload_probe") == nullptr) {
          std::_Exit(3);
        }
        SecurityConfig config;
        config.preload_policy = Policy::kExit;
        // Trust the build tree so only the injection is found.
        config.preload_trusted_dirs = {fs::canonical("/proc/self/exe")
                                           .parent_path()
                                           .parent_path()
                                           .parent_path()
                                           .parent_path()
                                           .string()};
        CheckPreloads(config, {}, "test");
        std::_Exit(0);
      },
      testing::ExitedWithCode(EXIT_FAILURE), "");
}

TEST_F(PreloadCheckDeathTest, AbortPolicyAbortsOnLdPreload) {
  // Straight from the build tree: a temp copy would be made again, and left
  // behind, by the re-executed child.
  setenv("LD_PRELOAD", PRELOAD_PROBE_PATH, 1);
  EXPECT_EXIT(
      {
        if (dlsym(RTLD_DEFAULT, "ihs_preload_probe") == nullptr) {
          std::_Exit(3);
        }
        SecurityConfig config;
        config.preload_policy = Policy::kAbort;
        CheckPreloads(config, {}, "test");
        std::_Exit(0);
      },
      testing::KilledBySignal(SIGABRT), "");
}

}  // namespace
