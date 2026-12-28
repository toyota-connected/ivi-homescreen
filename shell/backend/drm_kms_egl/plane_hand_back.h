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
#include <vector>

#include <drm-cxx/planes/plane_registry.hpp>

namespace homescreen {

// What a GL frame's flip does with the CRTC's planes as it takes the CRTC back
// from the plane compositor.
struct PlaneHandBack {
  uint32_t primary{0};        // shows the frame; 0 when there is none
  std::vector<uint32_t> off;  // turned off in the same commit
};

// Some controllers offer a CRTC several primary planes, and the plane
// compositor may have lit any of them: the frame goes on the first, and the
// others are turned off with the overlays.  Left on, one would claim the same
// zpos and the driver refuse the flip.  A plane in @p reserved belongs to
// another output on the card and is left alone, as is a cursor plane.
[[nodiscard]] inline PlaneHandBack PlanesToHandBack(
    const std::vector<const drm::planes::PlaneCapabilities*>& planes,
    const std::vector<uint32_t>& reserved) {
  PlaneHandBack out;
  for (const auto* p : planes) {
    if (p->type == drm::planes::DRMPlaneType::CURSOR ||
        std::find(reserved.begin(), reserved.end(), p->id) != reserved.end()) {
      continue;
    }
    if (p->type == drm::planes::DRMPlaneType::PRIMARY && out.primary == 0) {
      out.primary = p->id;
    } else {
      out.off.push_back(p->id);
    }
  }
  return out;
}

}  // namespace homescreen
