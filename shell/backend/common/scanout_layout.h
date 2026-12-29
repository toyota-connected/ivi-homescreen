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
#include <iterator>
#include <vector>

#include <drm_fourcc.h>
#include <vulkan/vulkan.h>

// The layouts to allocate an unrotated scanout buffer with, out of @p allowed,
// the ones both the GPU and the plane take.
//
// LINEAR, which every display imports. NVIDIA's proprietary driver takes it too
// but renders the image in its own blocks, which the display then reads as
// lines: the picture is unreadable. Its block layouts are drawn and scanned out
// correctly, so there the driver picks among those.
inline std::vector<uint64_t> UnrotatedScanoutModifiers(
    const std::vector<uint64_t>& allowed,
    const VkDriverId driver) {
  std::vector<uint64_t> modifiers;
  if (driver == VK_DRIVER_ID_NVIDIA_PROPRIETARY) {
    std::copy_if(allowed.begin(), allowed.end(), std::back_inserter(modifiers),
                 [](const uint64_t m) { return m != DRM_FORMAT_MOD_LINEAR; });
  }
  if (modifiers.empty()) {
    modifiers.push_back(DRM_FORMAT_MOD_LINEAR);
  }
  return modifiers;
}

// Whether a buffer of one of @p modifiers must be released to the display
// (VK_QUEUE_FAMILY_FOREIGN_EXT) before it is scanned out. The GPU may keep any
// layout but LINEAR compressed until then.
inline bool ScanoutNeedsRelease(const std::vector<uint64_t>& modifiers) {
  return std::any_of(modifiers.begin(), modifiers.end(), [](const uint64_t m) {
    return m != DRM_FORMAT_MOD_LINEAR;
  });
}
