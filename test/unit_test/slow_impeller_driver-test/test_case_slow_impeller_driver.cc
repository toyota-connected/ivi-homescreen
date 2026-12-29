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

// Which Vulkan drivers get the warning that Impeller is slow on them.

#include <gtest/gtest.h>

#include "backend/common/slow_impeller_driver.h"

namespace {

TEST(SlowUnderImpeller, RaspberryPiDriverBeforeTheFix) {
  EXPECT_TRUE(SlowUnderImpeller(VK_DRIVER_ID_MESA_V3DV,
                                VK_MAKE_API_VERSION(0, 25, 0, 7)));
  EXPECT_TRUE(SlowUnderImpeller(VK_DRIVER_ID_MESA_V3DV,
                                VK_MAKE_API_VERSION(0, 26, 2, 8)));
}

TEST(SlowUnderImpeller, NotFromTheFixOn) {
  EXPECT_FALSE(SlowUnderImpeller(VK_DRIVER_ID_MESA_V3DV,
                                 VK_MAKE_API_VERSION(0, 26, 3, 0)));
  EXPECT_FALSE(SlowUnderImpeller(VK_DRIVER_ID_MESA_V3DV,
                                 VK_MAKE_API_VERSION(0, 27, 0, 0)));
}

TEST(SlowUnderImpeller, NoOtherDriver) {
  EXPECT_FALSE(SlowUnderImpeller(VK_DRIVER_ID_MESA_RADV,
                                 VK_MAKE_API_VERSION(0, 26, 2, 2)));
  // A driver that does not fill the struct in.
  EXPECT_FALSE(SlowUnderImpeller(static_cast<VkDriverId>(0), 0));
}

}  // namespace
