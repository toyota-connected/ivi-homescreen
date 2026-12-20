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

#include "backend/wayland_vulkan/swapchain_extent.h"

namespace {

using wl_vulkan::SwapchainExtent;

constexpr VkExtent2D kUndefined{UINT32_MAX, UINT32_MAX};

VkSurfaceCapabilitiesKHR Caps(const VkExtent2D& current,
                              const VkExtent2D& max) {
  VkSurfaceCapabilitiesKHR caps{};
  caps.currentExtent = current;
  caps.minImageExtent = {16, 16};
  caps.maxImageExtent = max;
  return caps;
}

VkPhysicalDeviceProperties Device(const uint32_t vendor) {
  VkPhysicalDeviceProperties device{};
  device.vendorID = vendor;
  device.limits.maxImageDimension2D = 8192;
  return device;
}

void ExpectExtent(const VkExtent2D& got, uint32_t width, uint32_t height) {
  EXPECT_EQ(got.width, width);
  EXPECT_EQ(got.height, height);
}

constexpr uint32_t kOther = 0x1002;

TEST(SwapchainExtent, TakesTheSurfacesOwnSize) {
  for (const uint32_t vendor : {kOther, wl_vulkan::kVendorIdVsi}) {
    ExpectExtent(SwapchainExtent(Caps({800, 600}, {800, 600}), {1920, 1080},
                                 Device(vendor)),
                 800, 600);
  }
}

TEST(SwapchainExtent, TakesTheWindowsSizeWithinTheLimits) {
  const auto caps = Caps(kUndefined, {4096, 2048});
  ExpectExtent(SwapchainExtent(caps, {1920, 1080}, Device(kOther)), 1920, 1080);
  ExpectExtent(SwapchainExtent(caps, {5000, 3000}, Device(kOther)), 4096, 2048);
  ExpectExtent(SwapchainExtent(caps, {0, 4}, Device(kOther)), 16, 16);
}

// The limit VeriSilicon reports is the last swapchain's size.
TEST(SwapchainExtent, GrowsPastTheLimitVeriSiliconReports) {
  const auto caps = Caps(kUndefined, {1920, 720});
  const auto device = Device(wl_vulkan::kVendorIdVsi);
  ExpectExtent(SwapchainExtent(caps, {3840, 2160}, device), 3840, 2160);
  ExpectExtent(SwapchainExtent(caps, {640, 360}, device), 640, 360);
  ExpectExtent(SwapchainExtent(caps, {9000, 9000}, device), 8192, 8192);
}

}  // namespace
