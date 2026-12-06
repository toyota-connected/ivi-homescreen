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

#include "backend/common/egl_native_gbm.h"

using ihs::egl::VendorDestroysGbmDeviceAtExit;

TEST(EglNativeGbm, VivanteDestroysTheDeviceItself) {
  EXPECT_TRUE(VendorDestroysGbmDeviceAtExit("Vivante Corporation"));
  EXPECT_TRUE(VendorDestroysGbmDeviceAtExit("VIVANTE"));
  EXPECT_TRUE(VendorDestroysGbmDeviceAtExit("vivante corporation"));
}

TEST(EglNativeGbm, OtherVendorsLeaveItToTheApplication) {
  EXPECT_FALSE(VendorDestroysGbmDeviceAtExit("Mesa Project"));
  EXPECT_FALSE(VendorDestroysGbmDeviceAtExit("ARM"));
  EXPECT_FALSE(VendorDestroysGbmDeviceAtExit("Qualcomm, Inc."));
  EXPECT_FALSE(VendorDestroysGbmDeviceAtExit("NVIDIA"));
  EXPECT_FALSE(VendorDestroysGbmDeviceAtExit(""));
}

TEST(EglNativeGbm, NoDisplayMeansNo) {
  EXPECT_FALSE(ihs::egl::DestroysGbmDeviceAtExit(EGL_NO_DISPLAY));
}
