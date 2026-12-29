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

// Which layout a scanout buffer gets, and when it is released to the display.

#include <gtest/gtest.h>

#include "backend/common/scanout_layout.h"

namespace {

constexpr uint64_t kBlocks16 = 0x0300000000606014;
constexpr uint64_t kBlocks8 = 0x0300000000606013;
using Modifiers = std::vector<uint64_t>;

TEST(ScanoutLayout, LinearWhateverElseThePlaneTakes) {
  const Modifiers allowed{kBlocks8, kBlocks16, DRM_FORMAT_MOD_LINEAR};
  for (const VkDriverId driver :
       {VK_DRIVER_ID_MESA_RADV, VK_DRIVER_ID_MESA_V3DV,
        VK_DRIVER_ID_QUALCOMM_PROPRIETARY, VK_DRIVER_ID_MESA_TURNIP}) {
    EXPECT_EQ(UnrotatedScanoutModifiers(allowed, driver),
              Modifiers{DRM_FORMAT_MOD_LINEAR});
  }
}

TEST(ScanoutLayout, NvidiaGetsItsBlockLayoutsOnly) {
  EXPECT_EQ(
      UnrotatedScanoutModifiers({kBlocks8, kBlocks16, DRM_FORMAT_MOD_LINEAR},
                                VK_DRIVER_ID_NVIDIA_PROPRIETARY),
      (Modifiers{kBlocks8, kBlocks16}));
}

TEST(ScanoutLayout, NvidiaKeepsLinearWhereThePlaneTakesNothingElse) {
  EXPECT_EQ(UnrotatedScanoutModifiers({DRM_FORMAT_MOD_LINEAR},
                                      VK_DRIVER_ID_NVIDIA_PROPRIETARY),
            Modifiers{DRM_FORMAT_MOD_LINEAR});
}

TEST(ScanoutLayout, OnlyLinearIsNotReleased) {
  EXPECT_FALSE(ScanoutNeedsRelease({}));
  EXPECT_FALSE(ScanoutNeedsRelease({DRM_FORMAT_MOD_LINEAR}));
  EXPECT_TRUE(ScanoutNeedsRelease({kBlocks16}));
  EXPECT_TRUE(ScanoutNeedsRelease({kBlocks16, DRM_FORMAT_MOD_LINEAR}));
}

}  // namespace
