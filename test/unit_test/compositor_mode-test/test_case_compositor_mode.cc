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

#include <gtest/gtest.h>

#include "backend/wayland_vulkan/compositor_mode.h"

using wl_vulkan::CompositorMode;
using wl_vulkan::ParseCompositorMode;
using wl_vulkan::UsesCompositor;

TEST(CompositorMode, ParsesTheThreeValues) {
  EXPECT_EQ(ParseCompositorMode("auto"), CompositorMode::kAuto);
  EXPECT_EQ(ParseCompositorMode("on"), CompositorMode::kOn);
  EXPECT_EQ(ParseCompositorMode("off"), CompositorMode::kOff);
}

TEST(CompositorMode, UnsetOrEmptyIsAuto) {
  EXPECT_EQ(ParseCompositorMode(std::nullopt), CompositorMode::kAuto);
  EXPECT_EQ(ParseCompositorMode(""), CompositorMode::kAuto);
}

TEST(CompositorMode, RefusesOtherValues) {
  for (const char* bad : {"planes", "gl", "ON", "yes", " auto"}) {
    EXPECT_FALSE(ParseCompositorMode(bad).has_value()) << bad;
  }
}

// An engine before 3.52 cannot render Impeller into a Vulkan backing store,
// so auto keeps Impeller on the root surface there.
TEST(CompositorMode, AutoTakesTheRootSurfaceUnderImpellerOnAnEngineThatCannot) {
  EXPECT_FALSE(UsesCompositor(CompositorMode::kAuto, true, true, false));
}

TEST(CompositorMode, AutoTakesTheCompositorUnderImpellerOnAnEngineThatCan) {
  EXPECT_TRUE(UsesCompositor(CompositorMode::kAuto, true, true, true));
}

// Skia renders into a backing store on any engine.
TEST(CompositorMode, AutoTakesTheCompositorUnderSkia) {
  for (const bool engine_can : {false, true}) {
    EXPECT_TRUE(UsesCompositor(CompositorMode::kAuto, false, true, engine_can));
  }
}

TEST(CompositorMode, OnAndOffApplyWhateverTheRendererAndEngine) {
  for (const bool impeller : {false, true}) {
    for (const bool engine_can : {false, true}) {
      EXPECT_TRUE(
          UsesCompositor(CompositorMode::kOn, impeller, true, engine_can));
      EXPECT_FALSE(
          UsesCompositor(CompositorMode::kOff, impeller, true, engine_can));
    }
  }
}

TEST(CompositorMode, NeverWithoutTheCompositorBuilt) {
  for (const auto mode :
       {CompositorMode::kAuto, CompositorMode::kOn, CompositorMode::kOff}) {
    for (const bool impeller : {false, true}) {
      EXPECT_FALSE(UsesCompositor(mode, impeller, false, true));
    }
  }
}
