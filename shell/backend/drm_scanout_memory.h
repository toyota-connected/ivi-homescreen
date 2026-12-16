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

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "view/compositor_surface_interface.h"

// Whether the display behind @p drm_fd has an IOMMU, from its device's
// iommu_group in sysfs. nullopt when the device cannot be looked up.
std::optional<bool> DisplayHasIommu(int drm_fd);

// Whether scanout must come from contiguous memory without asking the display.
// vc4 with no IOMMU (a Raspberry Pi 4) cannot be asked: the kernel takes a GPU
// buffer that happens to be contiguous, and one it has to copy to where the
// display can reach, and then scans out a copy that is never written again.
// The import works, and the screen is black or the next buffer is refused
// (#946, #955), or a view's picture stops and jumps between old frames (#954).
bool NeedsContiguousScanout(std::string_view kms_driver,
                            std::optional<bool> has_iommu);

// Whether buffers from the kernel exporter @p name (a dma-buf's exp_name) are
// always contiguous: a CMA heap, or a V4L2 device that decodes or captures
// into contiguous memory. DRM drivers all export as "drm", a GPU's scattered
// buffers included, so that one is not.
bool ExporterIsContiguous(std::string_view name);

// Which producers' buffers a display may scan out, going by where they are in
// memory. Used from one thread, the one that presents.
class ScanoutMemory {
 public:
  // Any buffer may be scanned out.
  ScanoutMemory() = default;
  // What the display behind @p drm_fd needs.
  explicit ScanoutMemory(int drm_fd);
  // Contiguous buffers only, whatever the display.
  static ScanoutMemory ContiguousOnly();

  [[nodiscard]] bool contiguous_only() const { return contiguous_only_; }

  // Whether every plane of @p db is in memory the display reads as the
  // producer writes it. Costs nothing where the display reads any memory, and
  // one fstat per fd once a buffer has been seen.
  [[nodiscard]] bool Scans(const ICompositorSurface::Dmabuf& db);

 private:
  [[nodiscard]] bool IsContiguous(int fd);

  struct Seen {
    uint64_t ino{0};  // 0: unused
    bool contiguous{false};
  };
  // Enough for the buffers of a few decoders. The kernel numbers dma-bufs and
  // does not use a number again, so an entry cannot come to mean another one.
  std::array<Seen, 64> seen_{};
  size_t next_{0};
  bool contiguous_only_{false};
  bool logged_{false};
};
