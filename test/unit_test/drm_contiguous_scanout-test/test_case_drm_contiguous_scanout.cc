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

#include <fcntl.h>
#include <unistd.h>

#include <optional>

#include "gtest/gtest.h"

TEST(DrmContiguousScanout, OnlyVc4WithoutAnIommuSkipsTheProbe) {
  EXPECT_TRUE(NeedsContiguousScanout("vc4", false));  // Raspberry Pi 4
  EXPECT_FALSE(NeedsContiguousScanout("vc4", true));  // Raspberry Pi 5
  EXPECT_FALSE(NeedsContiguousScanout("amdgpu", false));
  EXPECT_FALSE(NeedsContiguousScanout("imx-drm", false));
  EXPECT_FALSE(NeedsContiguousScanout("", false));
}

TEST(DrmContiguousScanout, AnUnknownIommuLeavesItToTheProbe) {
  EXPECT_FALSE(NeedsContiguousScanout("vc4", std::nullopt));
}

TEST(DrmContiguousScanout, AnFdWithNoDeviceHasNoAnswer) {
  EXPECT_EQ(DisplayHasIommu(-1), std::nullopt);
  const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  // A character device, but a virtual one with no device behind it.
  EXPECT_EQ(DisplayHasIommu(fd), std::nullopt);
  ::close(fd);
}

TEST(DrmContiguousScanout, OnlyContiguousExportersCount) {
  EXPECT_TRUE(ExporterIsContiguous("linux,cma"));
  EXPECT_TRUE(ExporterIsContiguous("default_cma_region"));
  EXPECT_TRUE(ExporterIsContiguous("reserved"));
  EXPECT_TRUE(ExporterIsContiguous("videobuf2_dma_contig"));  // V4L2 decoders
  EXPECT_FALSE(ExporterIsContiguous("drm"));                  // any GPU
  EXPECT_FALSE(ExporterIsContiguous("system"));
  EXPECT_FALSE(ExporterIsContiguous("videobuf2_dma_sg"));
  EXPECT_FALSE(ExporterIsContiguous("videobuf2_vmalloc"));
  EXPECT_FALSE(ExporterIsContiguous(""));
}

TEST(DrmContiguousScanout,
     ABufferOfUnknownMemoryIsCompositedOnlyWhereItMatters) {
  const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  ICompositorSurface::Dmabuf db;
  db.fd[0] = fd;
  db.plane_count = 1;

  ScanoutMemory any;
  EXPECT_FALSE(any.contiguous_only());
  EXPECT_TRUE(any.Scans(db));

  ScanoutMemory contiguous = ScanoutMemory::ContiguousOnly();
  EXPECT_TRUE(contiguous.contiguous_only());
  EXPECT_FALSE(contiguous.Scans(db));
  EXPECT_FALSE(contiguous.Scans(db));  // remembered
  ::close(fd);
}

TEST(DrmContiguousScanout, AnFdThatIsNoDisplayHasNoLimit) {
  EXPECT_FALSE(ScanoutMemory(-1).contiguous_only());
}
