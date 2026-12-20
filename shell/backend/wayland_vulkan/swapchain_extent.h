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

#pragma once

#include <algorithm>
#include <cstdint>

#include <vulkan/vulkan.h>

namespace wl_vulkan {

// VK_VENDOR_ID_VSI (Vivante GPUs, as on the i.MX 8M Plus).
inline constexpr uint32_t kVendorIdVsi = 0x10002;

/**
 * @brief The size to make a window's swapchain images.
 *
 * The surface's own size when it has one; a Wayland surface has none, and
 * takes the window's, within the surface's limits.
 *
 * VeriSilicon's driver (up to at least 6.4.11.p4) reports the last swapchain's
 * size as the largest, for as long as the wl_surface lives. Neither destroying
 * the swapchain nor a new VkSurfaceKHR resets it, so a window could shrink but
 * never grow. It does make larger images when asked; there the limit is the
 * device's.
 */
inline VkExtent2D SwapchainExtent(const VkSurfaceCapabilitiesKHR& caps,
                                  const VkExtent2D& window,
                                  const VkPhysicalDeviceProperties& device) {
  if (caps.currentExtent.width != UINT32_MAX) {
    return caps.currentExtent;
  }
  VkExtent2D max = caps.maxImageExtent;
  if (device.vendorID == kVendorIdVsi) {
    max.width = max.height = device.limits.maxImageDimension2D;
  }
  return {
      std::max(caps.minImageExtent.width, std::min(max.width, window.width)),
      std::max(caps.minImageExtent.height,
               std::min(max.height, window.height))};
}

}  // namespace wl_vulkan
