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

#include "security/tracer_check.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include <gtest/gtest.h>

namespace {

using ihs::security::CurrentTracer;
using ihs::security::LoadSecurityConfig;
using ihs::security::ParseTracerPid;
using ihs::security::ParseTracerPolicy;
using ihs::security::SecurityConfig;
using ihs::security::TracerMonitor;
using ihs::security::TracerPolicy;

// A child process that ptrace-seizes this one for as long as it lives.  SEIZE
// rather than ATTACH: it does not stop us, which is how strace -p looks.
class ScopedTracer {
 public:
  ScopedTracer() {
    // Yama (ptrace_scope 1) lets only an ancestor attach; allow any process
    // for the test's lifetime.  EINVAL without Yama, which is fine.
    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
    int ready[2];
    if (pipe2(ready, O_CLOEXEC) != 0 || pipe2(done_, O_CLOEXEC) != 0) {
      return;
    }
    const pid_t target = getpid();
    pid_ = fork();
    if (pid_ == 0) {
      close(ready[0]);
      close(done_[1]);
      const char ok =
          ptrace(PTRACE_SEIZE, target, nullptr, nullptr) == 0 ? 1 : 0;
      (void)!write(ready[1], &ok, 1);
      // Act like strace: a tracee stops at each signal until its tracer lets
      // it go, so pass every one on (abort()'s SIGABRT, for one).  Leave when
      // the parent closes its end of the pipe or the tracee is gone.
      for (;;) {
        pollfd done{done_[0], POLLIN, 0};
        if (poll(&done, 1, 10) != 0) {
          break;
        }
        int status;
        if (waitpid(target, &status, __WALL | WNOHANG) == target) {
          if (WIFEXITED(status) || WIFSIGNALED(status)) {
            break;
          }
          if (WIFSTOPPED(status)) {
            ptrace(PTRACE_CONT, target, nullptr,
                   reinterpret_cast<void*>(
                       static_cast<intptr_t>(WSTOPSIG(status))));
          }
        }
      }
      _exit(0);
    }
    close(ready[1]);
    close(done_[0]);
    char ok = 0;
    attached_ = pid_ > 0 && read(ready[0], &ok, 1) == 1 && ok == 1;
    close(ready[0]);
  }

  ~ScopedTracer() {
    close(done_[1]);
    if (pid_ > 0) {
      int status;
      waitpid(pid_, &status, 0);
    }
    prctl(PR_SET_PTRACER, 0, 0, 0, 0);
  }

  ScopedTracer(const ScopedTracer&) = delete;
  ScopedTracer& operator=(const ScopedTracer&) = delete;

  [[nodiscard]] bool attached() const { return attached_; }
  [[nodiscard]] pid_t pid() const { return pid_; }

 private:
  pid_t pid_ = -1;
  int done_[2] = {-1, -1};
  bool attached_ = false;
};

std::string WriteToml(const std::string& name, const std::string& text) {
  const auto path = std::filesystem::path(testing::TempDir()) / name;
  std::ofstream(path) << text;
  return path.string();
}

std::string SelfExe() {
  return std::filesystem::read_symlink("/proc/self/exe").string();
}

bool PtraceAllowed() {
  const ScopedTracer probe;
  return probe.attached();
}

// Exit code for a death-test child whose tracer could not attach; neither
// policy produces it, so the expectation fails instead of passing by chance.
constexpr int kNotAttached = 3;

SecurityConfig Policy(const TracerPolicy policy) {
  SecurityConfig config;
  config.tracer_policy = policy;
  return config;
}

TEST(TracerCheck, ParsesTracerPid) {
  EXPECT_EQ(ParseTracerPid("Name:\tx\nTracerPid:\t0\nUid:\t1\n"), 0);
  EXPECT_EQ(ParseTracerPid("Name:\tx\nTracerPid:\t4321\n"), 4321);
  EXPECT_EQ(ParseTracerPid("TracerPid:  77"), 77);
}

TEST(TracerCheck, RejectsAMissingOrMalformedTracerPid) {
  EXPECT_EQ(ParseTracerPid(""), std::nullopt);
  EXPECT_EQ(ParseTracerPid("Name:\tx\nPid:\t5\n"), std::nullopt);
  EXPECT_EQ(ParseTracerPid("TracerPid:\t\n"), std::nullopt);
  EXPECT_EQ(ParseTracerPid("TracerPid:\t12a\n"), std::nullopt);
  EXPECT_EQ(ParseTracerPid("TracerPid:\t-1\n"), std::nullopt);
  EXPECT_EQ(ParseTracerPid("TracerPid:\t99999999999\n"), std::nullopt);
  // Only a field at the start of a line counts.
  EXPECT_EQ(ParseTracerPid("XTracerPid:\t5\n"), std::nullopt);
}

TEST(TracerCheck, ParsesPolicies) {
  EXPECT_EQ(ParseTracerPolicy("off"), TracerPolicy::kOff);
  EXPECT_EQ(ParseTracerPolicy("log"), TracerPolicy::kLog);
  EXPECT_EQ(ParseTracerPolicy("exit"), TracerPolicy::kExit);
  EXPECT_EQ(ParseTracerPolicy("abort"), TracerPolicy::kAbort);
  EXPECT_EQ(ParseTracerPolicy("Exit"), std::nullopt);
  EXPECT_EQ(ParseTracerPolicy(""), std::nullopt);
}

TEST(TracerCheck, LoadsTheSecurityTable) {
  const auto config = LoadSecurityConfig(WriteToml("ok.toml", R"(
[security]
tracer_policy = "exit"
tracer_check_interval_ms = 500
deny_attach = true
)"));
  EXPECT_EQ(config.tracer_policy, TracerPolicy::kExit);
  EXPECT_EQ(config.tracer_check_interval_ms, 500u);
  EXPECT_TRUE(config.deny_attach);
}

TEST(TracerCheck, KeepsDefaultsForMissingOrBadValues) {
  for (const auto& path :
       {std::string(), std::string("/nonexistent/ihs-security.toml"),
        WriteToml("none.toml", "[global]\napp_id = \"x\"\n")}) {
    const auto config = LoadSecurityConfig(path);
    EXPECT_EQ(config.tracer_policy, TracerPolicy::kOff) << path;
    EXPECT_EQ(config.tracer_check_interval_ms, 0u) << path;
    EXPECT_FALSE(config.deny_attach) << path;
  }
  const auto bad = LoadSecurityConfig(WriteToml("bad.toml", R"(
[security]
tracer_policy = "kill"
tracer_check_interval_ms = 5
)"));
  EXPECT_EQ(bad.tracer_policy, TracerPolicy::kOff);
  EXPECT_EQ(bad.tracer_check_interval_ms, 0u);
}

TEST(TracerCheck, NoTracerByDefault) {
  // Fails when the test itself runs under strace or gdb, which is correct.
  EXPECT_FALSE(CurrentTracer().has_value());
  const TracerMonitor monitor(Policy(TracerPolicy::kLog), {});
  EXPECT_FALSE(monitor.CheckNow());
}

TEST(TracerCheck, SeesAnAttachedTracer) {
  const ScopedTracer tracer;
  if (!tracer.attached()) {
    GTEST_SKIP() << "ptrace is not permitted here";
  }
  const auto found = CurrentTracer();
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(found->pid, tracer.pid());
  EXPECT_EQ(found->exe, SelfExe());
  const TracerMonitor monitor(Policy(TracerPolicy::kLog), {});
  EXPECT_TRUE(monitor.CheckNow());
}

TEST(TracerCheck, OffDoesNotLook) {
  const ScopedTracer tracer;
  if (!tracer.attached()) {
    GTEST_SKIP() << "ptrace is not permitted here";
  }
  const TracerMonitor monitor(Policy(TracerPolicy::kOff), {});
  EXPECT_FALSE(monitor.CheckNow());
}

TEST(TracerCheck, IgnoresAnAllowedTracer) {
  // The tracer is a fork of this test, so its exe is ours: allowing it stands
  // in for allowing crashpad_handler.
  const ScopedTracer tracer;
  if (!tracer.attached()) {
    GTEST_SKIP() << "ptrace is not permitted here";
  }
  const TracerMonitor monitor(Policy(TracerPolicy::kLog), {SelfExe()});
  EXPECT_FALSE(monitor.CheckNow());
}

TEST(TracerCheck, PeriodicCheckRunsAndStops) {
  SecurityConfig config = Policy(TracerPolicy::kLog);
  config.tracer_check_interval_ms = 100;
  // Constructed and destroyed with a tracer attached mid-way: the thread must
  // keep running through it and join promptly.
  const TracerMonitor monitor(config, {});
  {
    const ScopedTracer tracer;
    if (!tracer.attached()) {
      GTEST_SKIP() << "ptrace is not permitted here";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
}

class TracerCheckDeathTest : public testing::Test {
 protected:
  void SetUp() override {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    if (!PtraceAllowed()) {
      GTEST_SKIP() << "ptrace is not permitted here";
    }
  }
};

TEST_F(TracerCheckDeathTest, ExitPolicyExits) {
  EXPECT_EXIT(
      {
        const ScopedTracer tracer;
        if (!tracer.attached()) {
          std::_Exit(kNotAttached);
        }
        const TracerMonitor monitor(Policy(TracerPolicy::kExit), {});
        std::_Exit(0);  // reached only if the policy did nothing
      },
      testing::ExitedWithCode(EXIT_FAILURE), "");
}

TEST_F(TracerCheckDeathTest, AbortPolicyAborts) {
  EXPECT_EXIT(
      {
        const ScopedTracer tracer;
        if (!tracer.attached()) {
          std::_Exit(kNotAttached);
        }
        const TracerMonitor monitor(Policy(TracerPolicy::kAbort), {});
        std::_Exit(0);
      },
      testing::KilledBySignal(SIGABRT), "");
}

TEST_F(TracerCheckDeathTest, DenyAttachRefusesATracer) {
  // Not dumpable: a non-root tracer can no longer seize us.  Root has
  // CAP_SYS_PTRACE and attaches anyway, so the check is skipped there.
  if (geteuid() == 0) {
    GTEST_SKIP() << "root can attach regardless";
  }
  EXPECT_EXIT(
      {
        SecurityConfig config;
        config.deny_attach = true;
        const TracerMonitor monitor(config, {});
        const ScopedTracer tracer;
        std::_Exit(tracer.attached() ? 1 : 0);
      },
      testing::ExitedWithCode(0), "");
}

}  // namespace
