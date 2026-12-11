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
#include <mutex>
#include <unordered_map>
#include <vector>

namespace drm_kms_vulkan {

// The KMS planes each output of one card holds (#1005). Overlay planes can
// be shared between CRTCs; without this, two outputs' scenes could each put
// a layer on the same one, and one commit would fail for a plane the other
// armed. Each output's scene leaves out the planes the others hold, and
// blends when what is left does not fit its layers.
//
// An output holds the planes its last successful commit armed. On the plane
// path a plane only enters or leaves in a blocking modeset commit, so one an
// output drops is off its CRTC when that commit returns, and free to take.
class PlaneClaims {
 public:
  // The planes held by every output but @p owner.
  [[nodiscard]] std::vector<uint32_t> HeldByOthers(const void* owner) const {
    const std::lock_guard<std::mutex> lock(mu_);
    std::vector<uint32_t> out;
    for (const auto& [o, planes] : held_) {
      if (o != owner) {
        out.insert(out.end(), planes.begin(), planes.end());
      }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
  }

  // @p owner's last commit armed @p planes; they are its until its next.
  void Set(const void* owner, std::vector<uint32_t> planes) {
    const std::lock_guard<std::mutex> lock(mu_);
    held_[owner] = std::move(planes);
  }

  // @p owner is gone, and with it every plane it held.
  void Release(const void* owner) {
    const std::lock_guard<std::mutex> lock(mu_);
    held_.erase(owner);
  }

 private:
  mutable std::mutex mu_;
  std::unordered_map<const void*, std::vector<uint32_t>> held_;
};

}  // namespace drm_kms_vulkan
