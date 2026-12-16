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

#include "backend/drm_scanout_memory.h"

#include <sys/stat.h>
#include <sys/sysmacros.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include <xf86drm.h>

#include "logging.h"

namespace {

// The exporter of the dma-buf behind @p fd, or empty when the kernel does not
// say (not a dma-buf, or no /proc).
std::string ExporterOf(const int fd) {
  std::ifstream info("/proc/self/fdinfo/" + std::to_string(fd));
  constexpr std::string_view kKey = "exp_name:";
  for (std::string line; std::getline(info, line);) {
    if (line.compare(0, kKey.size(), kKey) == 0) {
      const size_t at = line.find_first_not_of(" \t", kKey.size());
      return at == std::string::npos ? std::string{} : line.substr(at);
    }
  }
  return {};
}

}  // namespace

std::optional<bool> DisplayHasIommu(const int drm_fd) {
  struct stat st{};
  if (::fstat(drm_fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
    return std::nullopt;
  }
  const std::filesystem::path device =
      "/sys/dev/char/" + std::to_string(major(st.st_rdev)) + ":" +
      std::to_string(minor(st.st_rdev)) + "/device";
  std::error_code ec;
  if (!std::filesystem::exists(device, ec)) {
    return std::nullopt;
  }
  return std::filesystem::exists(device / "iommu_group", ec);
}

bool NeedsContiguousScanout(const std::string_view kms_driver,
                            const std::optional<bool> has_iommu) {
  return kms_driver == "vc4" && has_iommu == false;
}

bool ExporterIsContiguous(const std::string_view name) {
  // The heaps take their names from the device tree ("linux,cma",
  // "default_cma_region", "reserved"); see ContiguousAllocator.
  return name.find("cma") != std::string_view::npos || name == "reserved" ||
         name == "videobuf2_dma_contig";
}

ScanoutMemory::ScanoutMemory(const int drm_fd) {
  if (drmVersion* v = drm_fd >= 0 ? drmGetVersion(drm_fd) : nullptr;
      v != nullptr) {
    contiguous_only_ = NeedsContiguousScanout(
        v->name != nullptr ? std::string_view(v->name) : std::string_view{},
        DisplayHasIommu(drm_fd));
    drmFreeVersion(v);
  }
}

ScanoutMemory ScanoutMemory::ContiguousOnly() {
  ScanoutMemory m;
  m.contiguous_only_ = true;
  return m;
}

bool ScanoutMemory::Scans(const ICompositorSurface::Dmabuf& db) {
  if (!contiguous_only_) {
    return true;
  }
  for (uint32_t p = 0; p < std::min(db.plane_count, 4U); ++p) {
    if (p > 0 && db.fd[p] == db.fd[p - 1]) {
      continue;
    }
    if (!IsContiguous(db.fd[p])) {
      if (!logged_) {
        logged_ = true;
        ihs::log::info(
            "[ScanoutMemory] this display reads only contiguous memory, and a "
            "platform view's buffer is from '{}'; such views are composited",
            ExporterOf(db.fd[p]));
      }
      return false;
    }
  }
  return true;
}

bool ScanoutMemory::IsContiguous(const int fd) {
  struct stat st{};
  if (::fstat(fd, &st) != 0) {
    return false;
  }
  const auto ino = static_cast<uint64_t>(st.st_ino);
  const auto it = std::find_if(seen_.begin(), seen_.end(),
                               [ino](const Seen& s) { return s.ino == ino; });
  if (ino != 0 && it != seen_.end()) {
    return it->contiguous;
  }
  const bool contiguous = ExporterIsContiguous(ExporterOf(fd));
  seen_[next_] = {ino, contiguous};
  next_ = (next_ + 1) % seen_.size();
  return contiguous;
}
