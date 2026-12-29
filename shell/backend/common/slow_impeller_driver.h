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

#include <cstdint>

#include <vulkan/vulkan.h>

// Whether Impeller is very slow on this Vulkan driver for want of an update.
//
// For some blend modes Impeller reads the attachment it is drawing into, with
// a barrier inside the render pass before each such draw. Mesa's driver for
// the Raspberry Pi (V3DV) before 26.3 ends the GPU job at that barrier, so the
// whole multisampled frame goes out to memory and back every time: a Rive scene
// with 45 of them ran at 2 fps on a Pi 5, and at 60 with 26.3.3.
// https://gitlab.freedesktop.org/mesa/mesa/-/merge_requests/43939
constexpr bool SlowUnderImpeller(const VkDriverId driver,
                                 const uint32_t driver_version) {
  return driver == VK_DRIVER_ID_MESA_V3DV &&
         driver_version < VK_MAKE_API_VERSION(0, 26, 3, 0);
}

inline constexpr char kSlowUnderImpellerWarning[] =
    "Impeller is very slow with some blend modes on this Vulkan driver. Update "
    "Mesa to 26.3 or later, or use Skia (--engine-arg=--enable-impeller=false) "
    "or an EGL backend";
