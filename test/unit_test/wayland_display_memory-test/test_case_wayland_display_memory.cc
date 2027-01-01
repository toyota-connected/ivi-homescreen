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

#include "wayland/display_memory.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <string>

namespace fs = std::filesystem;

// A /sys/class/drm of its own, laid out as the kernel's.
class DisplayMemory : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string dir = (fs::temp_directory_path() / "ihs-drm-XXXXXX").string();
    ASSERT_NE(::mkdtemp(dir.data()), nullptr);
    root_ = dir;
  }
  void TearDown() override { fs::remove_all(root_); }

  void Card(const std::string& name,
            const std::string& driver,
            const bool iommu) const {
    const fs::path device = root_ / name / "device";
    fs::create_directories(device);
    fs::create_symlink("../../bus/platform/drivers/" + driver,
                       device / "driver");
    if (iommu) {
      fs::create_symlink("../../kernel/iommu_groups/1", device / "iommu_group");
    }
    // A connector's device is its card, which has no driver link of its own.
    fs::create_directories(root_ / (name + "-HDMI-A-1") / "device");
  }

  fs::path root_;
};

TEST_F(DisplayMemory, ARaspberryPi4Copies) {
  Card("card0", "v3d", false);
  Card("card1", "vc4-drm", false);
  EXPECT_TRUE(DisplayCopiesGpuBuffers(root_));
}

// The link to the group dangles here, as it does in a sandbox that hides it.
TEST_F(DisplayMemory, ARaspberryPi5DoesNot) {
  Card("card0", "v3d", false);
  Card("card1", "drm-rp1-dsi", true);
  Card("card2", "vc4-drm", true);
  EXPECT_FALSE(DisplayCopiesGpuBuffers(root_));
}

TEST_F(DisplayMemory, OtherDisplaysWithoutAnIommuDoNot) {
  Card("card0", "panthor", false);
  Card("card1", "rockchip-drm", false);
  EXPECT_FALSE(DisplayCopiesGpuBuffers(root_));
}

TEST_F(DisplayMemory, NoDisplaysAtAll) {
  EXPECT_FALSE(DisplayCopiesGpuBuffers(root_));
  EXPECT_FALSE(DisplayCopiesGpuBuffers(root_ / "missing"));
}
