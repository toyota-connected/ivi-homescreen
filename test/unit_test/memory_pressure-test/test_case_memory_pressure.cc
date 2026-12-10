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

#include "memory_pressure.h"

#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "asio/io_context.hpp"
#include "gtest/gtest.h"

using homescreen::LowMemoryLatch;
using homescreen::MemInfo;
using homescreen::MemoryPressureConfigFrom;
using homescreen::MemoryPressureMode;
using homescreen::MemoryPressureMonitor;
using homescreen::PressureEpisode;

TEST(MemoryPressure, Modes) {
  EXPECT_EQ(homescreen::ParseMemoryPressureMode("off"),
            MemoryPressureMode::kOff);
  EXPECT_EQ(homescreen::ParseMemoryPressureMode("auto"),
            MemoryPressureMode::kAuto);
  EXPECT_EQ(homescreen::ParseMemoryPressureMode("psi"),
            MemoryPressureMode::kPsi);
  EXPECT_EQ(homescreen::ParseMemoryPressureMode("meminfo"),
            MemoryPressureMode::kMeminfo);
  EXPECT_FALSE(homescreen::ParseMemoryPressureMode("on").has_value());
}

TEST(MemoryPressure, PsiTriggerIsInMicroseconds) {
  EXPECT_EQ(homescreen::PsiTrigger(150, 2000), "some 150000 2000000");
}

TEST(MemoryPressure, ConfigDefaultsAndBounds) {
  std::vector<std::string> errors;
  auto c = MemoryPressureConfigFrom({}, {}, {}, {}, &errors);
  EXPECT_EQ(c.mode, MemoryPressureMode::kOff);
  EXPECT_EQ(c.stall_ms, 150U);
  EXPECT_EQ(c.window_ms, 2000U);
  EXPECT_EQ(c.available_percent, 5U);
  EXPECT_TRUE(errors.empty());

  c = MemoryPressureConfigFrom(std::string("meminfo"), 300, 4000, 10, &errors);
  EXPECT_EQ(c.mode, MemoryPressureMode::kMeminfo);
  EXPECT_EQ(c.stall_ms, 300U);
  EXPECT_EQ(c.window_ms, 4000U);
  EXPECT_EQ(c.available_percent, 10U);
  EXPECT_TRUE(errors.empty());

  // Out of range keeps the default and says so.
  c = MemoryPressureConfigFrom(std::string("psi"), 5000, 20000, 0, &errors);
  EXPECT_EQ(c.mode, MemoryPressureMode::kPsi);
  EXPECT_EQ(c.window_ms, 2000U);
  EXPECT_EQ(c.stall_ms, 150U);
  EXPECT_EQ(c.available_percent, 5U);
  EXPECT_EQ(errors.size(), 3U);

  // A mode it does not know leaves the notices off.
  errors.clear();
  c = MemoryPressureConfigFrom(std::string("on"), {}, {}, {}, &errors);
  EXPECT_EQ(c.mode, MemoryPressureMode::kOff);
  EXPECT_EQ(errors.size(), 1U);
}

// Tuning with no source does nothing, so it is reported.
TEST(MemoryPressure, TuningWithoutAModeIsReported) {
  std::vector<std::string> errors;
  auto c = MemoryPressureConfigFrom({}, {}, {}, 10, &errors);
  EXPECT_EQ(c.mode, MemoryPressureMode::kOff);
  ASSERT_EQ(errors.size(), 1U);
  EXPECT_NE(errors[0].find("memory_pressure is off"), std::string::npos);

  errors.clear();
  c = MemoryPressureConfigFrom(std::string("off"), 300, {}, {}, &errors);
  EXPECT_EQ(errors.size(), 1U);

  errors.clear();
  c = MemoryPressureConfigFrom(std::string("auto"), {}, {}, 10, &errors);
  EXPECT_TRUE(errors.empty());
}

TEST(MemoryPressure, ParsesMeminfo) {
  const auto m = homescreen::ParseMemInfo(
      "MemTotal:        8045068 kB\n"
      "MemFree:          123456 kB\n"
      "MemAvailable:     402253 kB\n");
  ASSERT_TRUE(m.has_value());
  EXPECT_EQ(m->total_kb, 8045068U);
  EXPECT_EQ(m->available_kb, 402253U);
  EXPECT_FALSE(homescreen::ParseMemInfo("MemTotal: 100 kB\n"));
  EXPECT_FALSE(homescreen::ParseMemInfo("MemTotal: 0 kB\nMemAvailable: 0 kB"));
  EXPECT_FALSE(homescreen::ParseMemInfo(""));
}

// Once on the way down; again only after recovering past the margin.
TEST(MemoryPressure, LatchFiresOncePerEpisode) {
  LowMemoryLatch latch(5);
  EXPECT_FALSE(latch.Update(MemInfo{1000, 100}));  // 10 %
  EXPECT_TRUE(latch.Update(MemInfo{1000, 49}));    // 4.9 %
  EXPECT_FALSE(latch.Update(MemInfo{1000, 10}));
  EXPECT_FALSE(latch.Update(MemInfo{1000, 60}));  // 6 %: not past 7 %
  EXPECT_FALSE(latch.Update(MemInfo{1000, 40}));
  EXPECT_FALSE(latch.Update(MemInfo{1000, 70}));  // 7 %: re-armed
  EXPECT_TRUE(latch.Update(MemInfo{1000, 40}));
}

TEST(MemoryPressure, EpisodeEndsAfterAQuietSpell) {
  PressureEpisode e;
  const auto t0 = std::chrono::steady_clock::time_point{};
  EXPECT_TRUE(e.Event(t0));
  EXPECT_FALSE(e.Event(t0 + std::chrono::seconds(2)));
  EXPECT_FALSE(e.Event(t0 + std::chrono::seconds(11)));  // still in it
  EXPECT_TRUE(e.Event(t0 + std::chrono::seconds(22)));
}

namespace {
class FakeProc : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() /
           ("ihs_mp_" + std::to_string(getpid()));
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
  }
  void TearDown() override { std::filesystem::remove_all(dir_); }
  std::filesystem::path dir_;
};
}  // namespace

TEST_F(FakeProc, AutoFallsBackToMeminfoWithoutPsi) {
  std::ofstream(dir_ / "meminfo")
      << "MemTotal: 1000 kB\nMemAvailable: 900 kB\n";
  asio::io_context ioc;
  homescreen::MemoryPressureConfig c;
  c.mode = MemoryPressureMode::kAuto;
  MemoryPressureMonitor m(ioc, c, [](const std::string&) {}, dir_.string());
  EXPECT_EQ(m.Start(), MemoryPressureMode::kMeminfo);
}

TEST_F(FakeProc, NothingToWatchIsOff) {
  asio::io_context ioc;
  homescreen::MemoryPressureConfig c;
  c.mode = MemoryPressureMode::kAuto;
  MemoryPressureMonitor a(ioc, c, [](const std::string&) {}, dir_.string());
  EXPECT_EQ(a.Start(), MemoryPressureMode::kOff);
  c.mode = MemoryPressureMode::kPsi;
  MemoryPressureMonitor b(ioc, c, [](const std::string&) {}, dir_.string());
  EXPECT_EQ(b.Start(), MemoryPressureMode::kOff);
  c.mode = MemoryPressureMode::kOff;
  std::ofstream(dir_ / "meminfo") << "MemTotal: 1000 kB\nMemAvailable: 9 kB\n";
  MemoryPressureMonitor off(ioc, c, [](const std::string&) {}, dir_.string());
  EXPECT_EQ(off.Start(), MemoryPressureMode::kOff);
}

// A real meminfo read: low from the first one, so one notice.
TEST_F(FakeProc, MeminfoNotifiesOnce) {
  std::ofstream(dir_ / "meminfo") << "MemTotal: 1000 kB\nMemAvailable: 9 kB\n";
  asio::io_context ioc;
  homescreen::MemoryPressureConfig c;
  c.mode = MemoryPressureMode::kMeminfo;
  std::vector<std::string> notices;
  MemoryPressureMonitor m(
      ioc, c, [&](const std::string& why) { notices.push_back(why); },
      dir_.string());
  ASSERT_EQ(m.Start(), MemoryPressureMode::kMeminfo);
  ioc.run_for(MemoryPressureMonitor::kMeminfoPeriod * 2 +
              std::chrono::milliseconds(500));
  ASSERT_EQ(notices.size(), 1U);
  EXPECT_NE(notices[0].find("MemAvailable 0 MiB"), std::string::npos)
      << notices[0];
  m.Stop();
}

// The real kernel, where it takes an unprivileged trigger: a 2 s window.
TEST(MemoryPressure, RealPsiTakesTheTrigger) {
  if (!std::filesystem::exists("/proc/pressure/memory")) {
    GTEST_SKIP() << "no PSI on this kernel";
  }
  asio::io_context ioc;
  homescreen::MemoryPressureConfig c;
  c.mode = MemoryPressureMode::kPsi;
  MemoryPressureMonitor m(ioc, c, [](const std::string&) {});
  const auto mode = m.Start();
  if (mode == MemoryPressureMode::kOff) {
    GTEST_SKIP() << "the kernel refused an unprivileged trigger";
  }
  EXPECT_EQ(mode, MemoryPressureMode::kPsi);
  ioc.run_for(std::chrono::milliseconds(50));
  m.Stop();
  ioc.run_for(std::chrono::milliseconds(50));
}
