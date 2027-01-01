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

#include <system_error>

bool DisplayCopiesGpuBuffers(const std::filesystem::path& drm_class) {
  std::error_code ec;
  for (std::filesystem::directory_iterator it(drm_class, ec), end;
       !ec && it != end; it.increment(ec)) {
    // Connectors (card1-HDMI-A-1) link to their card, which has no driver.
    const std::filesystem::path device = it->path() / "device";
    std::error_code none;
    const auto driver = std::filesystem::read_symlink(device / "driver", none);
    if (!none && driver.filename() == "vc4-drm" &&
        !std::filesystem::is_symlink(device / "iommu_group", none)) {
      return true;
    }
  }
  return false;
}
