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

#include <filesystem>

// Whether this host has a display that shows a stale copy of GPU memory: a
// Raspberry Pi 4 and older, whose vc4 display has no IOMMU. The kernel copies
// some GPU buffers once, when they are imported for the display, and never
// again. Under a compositor that puts the shell's window straight on a plane,
// the picture then jumps between old frames, and nothing reports an error. The
// DRM backends avoid it (drm_scanout_memory.h); a Wayland client has no say in
// what its compositor puts on a plane, so all it can do is tell.
//
// Goes by sysfs alone, since a Wayland client does not open the display.
// @p drm_class is a parameter for the tests.
bool DisplayCopiesGpuBuffers(
    const std::filesystem::path& drm_class = "/sys/class/drm");
