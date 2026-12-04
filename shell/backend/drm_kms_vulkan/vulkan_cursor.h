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
#include <memory>
#include <vector>

#include <vulkan/vulkan.h>

#include "display/cursor_sprite.h"

namespace wl_vulkan {
class LayerCompositor;
}

namespace homescreen {

// The drm_kms_vulkan backend's cursor where the display controller has no
// plane to show one on (no cursor plane, no free overlay: an i.MX 8M Plus
// LCDIF): the sprite is drawn into the frame, as GlCursor does on drm_kms_egl.
//
// The engine repaints every backing store in full each frame
// (avoid_backing_store_cache), so the sprite is blended into the store the
// frame scans out from, last in the backend's overlay pass, and nothing of it
// survives into the next frame. It costs that pass only on frames it shows;
// after kIdleHideNs without pointer motion it hides and the cost goes with it.
//
// Threading: as CursorSprite. Prepare()/Draw() run on the raster thread,
// recording the present's command buffer.
class VulkanCursor final : public CursorSprite {
 public:
  static constexpr uint64_t kIdleHideNs = 5'000'000'000ULL;

  // Null when the device cannot hold the sprite's texture.
  static std::unique_ptr<VulkanCursor> Create(VkPhysicalDevice physical,
                                              VkDevice device);
  // The device must be idle: a texture a frame still reads is freed here.
  ~VulkanCursor() override;

  // Whether a frame drawn now shows the cursor.
  [[nodiscard]] bool Showing() const { return Visible(); }

  // Raster thread, recording @p cmd outside any render pass. True when the
  // cursor shows this frame; a changed sprite is uploaded first. @p frame is
  // the backend's frame counter: a replaced texture is freed once the frames
  // that could still read it have retired.
  bool Prepare(VkCommandBuffer cmd, uint64_t frame);

  // Inside the backend's overlay pass, after Prepare() returned true: blend
  // the sprite with its hotspot at the pointer, in render pixels.
  void Draw(wl_vulkan::LayerCompositor& compositor, VkCommandBuffer cmd) const;

 private:
  struct Texture {
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    VkBuffer staging{VK_NULL_HANDLE};
    VkDeviceMemory staging_memory{VK_NULL_HANDLE};
    uint32_t w{0};
    uint32_t h{0};
    int32_t hot_x{0};  // in texels, the upscale applied
    int32_t hot_y{0};
    uint64_t retire_after{0};  // frame past which a replaced one is freed
  };

  // Frames a replaced texture is kept: past the backend's sync ring, so no
  // submit still reading it is in flight.
  static constexpr uint64_t kRetireFrames = 4;

  VulkanCursor(VkPhysicalDevice physical, VkDevice device)
      : CursorSprite(kIdleHideNs), physical_(physical), device_(device) {}

  bool Upload(VkCommandBuffer cmd, uint64_t frame);
  bool Allocate(Texture& t, const std::vector<uint8_t>& rgba);
  void Free(Texture& t) const;

  VkPhysicalDevice physical_;
  VkDevice device_;
  Texture texture_;
  std::vector<Texture> retired_;
  bool uploaded_{false};
  bool failed_{false};
};

}  // namespace homescreen
