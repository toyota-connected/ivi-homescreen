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

#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include <vulkan/vulkan.hpp>

#include "backend/drm_kms_vulkan/vulkan_cursor.h"

#include <cstring>

#include "backend/wayland_vulkan/wl_layer_compositor.h"
#include "logging.h"

namespace homescreen {

namespace {

const auto& d() {
  return vk::detail::defaultDispatchLoaderDynamic;
}

constexpr VkFormat kFormat = VK_FORMAT_R8G8B8A8_UNORM;

uint32_t MemoryType(VkPhysicalDevice physical,
                    const uint32_t bits,
                    const VkMemoryPropertyFlags want) {
  VkPhysicalDeviceMemoryProperties mem{};
  d().vkGetPhysicalDeviceMemoryProperties(physical, &mem);
  for (uint32_t i = 0; i < mem.memoryTypeCount; ++i) {
    if ((bits & (1U << i)) != 0 &&
        (mem.memoryTypes[i].propertyFlags & want) == want) {
      return i;
    }
  }
  return UINT32_MAX;
}

void Barrier(VkCommandBuffer cmd,
             VkImage image,
             const VkImageLayout from,
             const VkImageLayout to,
             const VkAccessFlags src_access,
             const VkAccessFlags dst_access,
             const VkPipelineStageFlags src_stage,
             const VkPipelineStageFlags dst_stage) {
  VkImageMemoryBarrier b{};
  b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcAccessMask = src_access;
  b.dstAccessMask = dst_access;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = image;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  d().vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr,
                           1, &b);
}

}  // namespace

std::unique_ptr<VulkanCursor> VulkanCursor::Create(VkPhysicalDevice physical,
                                                   VkDevice device) {
  if (physical == VK_NULL_HANDLE || device == VK_NULL_HANDLE) {
    return nullptr;
  }
  return std::unique_ptr<VulkanCursor>(new VulkanCursor(physical, device));
}

VulkanCursor::~VulkanCursor() {
  Free(texture_);
  for (Texture& t : retired_) {
    Free(t);
  }
}

bool VulkanCursor::Prepare(VkCommandBuffer cmd, const uint64_t frame) {
  // Free what no frame in flight can still read.
  for (auto it = retired_.begin(); it != retired_.end();) {
    if (frame >= it->retire_after) {
      Free(*it);
      it = retired_.erase(it);
    } else {
      ++it;
    }
  }
  if (failed_ || !Showing()) {
    return false;
  }
  if (ApplyPendingShape() || !uploaded_) {
    if (!Upload(cmd, frame)) {
      failed_ = true;
      ihs::log::error("[VulkanCursor] sprite upload failed; no cursor");
      return false;
    }
  }
  return true;
}

void VulkanCursor::Draw(wl_vulkan::LayerCompositor& compositor,
                        VkCommandBuffer cmd) const {
  const int32_t x = x_.load(std::memory_order_relaxed) - texture_.hot_x;
  const int32_t y = y_.load(std::memory_order_relaxed) - texture_.hot_y;
  // Drawn at its own size, so the sampler's filter does not soften it.
  compositor.DrawLayer(cmd, texture_.image, kFormat,
                       VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY,
                       VK_SAMPLER_YCBCR_RANGE_ITU_FULL, x, y,
                       static_cast<int32_t>(texture_.w),
                       static_cast<int32_t>(texture_.h));
}

bool VulkanCursor::Upload(VkCommandBuffer cmd, const uint64_t frame) {
  // The embedded arrow is upscaled here, nearest neighbour, so it is drawn
  // texel for pixel.
  const uint32_t s = scale_ == 0 ? 1 : scale_;
  const uint32_t w = w_ * s;
  const uint32_t h = h_ * s;
  std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      std::memcpy(rgba.data() + (static_cast<size_t>(y) * w + x) * 4,
                  rgba_.data() + (static_cast<size_t>(y / s) * w_ + x / s) * 4,
                  4);
    }
  }

  Texture t;
  t.w = w;
  t.h = h;
  t.hot_x = hot_x_ * static_cast<int32_t>(s);
  t.hot_y = hot_y_ * static_cast<int32_t>(s);
  if (!Allocate(t, rgba)) {
    Free(t);
    return false;
  }

  Barrier(cmd, t.image, VK_IMAGE_LAYOUT_UNDEFINED,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  VkBufferImageCopy region{};
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.imageExtent = {w, h, 1};
  d().vkCmdCopyBufferToImage(cmd, t.staging, t.image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  Barrier(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

  if (uploaded_) {
    texture_.retire_after = frame + kRetireFrames;
    retired_.push_back(texture_);
  }
  texture_ = t;
  uploaded_ = true;
  return true;
}

bool VulkanCursor::Allocate(Texture& t, const std::vector<uint8_t>& rgba) {
  VkImageCreateInfo ic{};
  ic.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  ic.imageType = VK_IMAGE_TYPE_2D;
  ic.format = kFormat;
  ic.extent = {t.w, t.h, 1};
  ic.mipLevels = 1;
  ic.arrayLayers = 1;
  ic.samples = VK_SAMPLE_COUNT_1_BIT;
  ic.tiling = VK_IMAGE_TILING_OPTIMAL;
  ic.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  ic.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (d().vkCreateImage(device_, &ic, nullptr, &t.image) != VK_SUCCESS) {
    return false;
  }
  VkMemoryRequirements req{};
  d().vkGetImageMemoryRequirements(device_, t.image, &req);
  VkMemoryAllocateInfo mai{};
  mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = MemoryType(physical_, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (mai.memoryTypeIndex == UINT32_MAX ||
      d().vkAllocateMemory(device_, &mai, nullptr, &t.memory) != VK_SUCCESS ||
      d().vkBindImageMemory(device_, t.image, t.memory, 0) != VK_SUCCESS) {
    return false;
  }

  VkBufferCreateInfo bc{};
  bc.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  bc.size = rgba.size();
  bc.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  bc.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (d().vkCreateBuffer(device_, &bc, nullptr, &t.staging) != VK_SUCCESS) {
    return false;
  }
  d().vkGetBufferMemoryRequirements(device_, t.staging, &req);
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = MemoryType(physical_, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  if (mai.memoryTypeIndex == UINT32_MAX ||
      d().vkAllocateMemory(device_, &mai, nullptr, &t.staging_memory) !=
          VK_SUCCESS ||
      d().vkBindBufferMemory(device_, t.staging, t.staging_memory, 0) !=
          VK_SUCCESS) {
    return false;
  }
  void* mapped = nullptr;
  if (d().vkMapMemory(device_, t.staging_memory, 0, VK_WHOLE_SIZE, 0,
                      &mapped) != VK_SUCCESS) {
    return false;
  }
  std::memcpy(mapped, rgba.data(), rgba.size());
  d().vkUnmapMemory(device_, t.staging_memory);
  return true;
}

void VulkanCursor::Free(Texture& t) const {
  if (t.staging != VK_NULL_HANDLE) {
    d().vkDestroyBuffer(device_, t.staging, nullptr);
  }
  if (t.staging_memory != VK_NULL_HANDLE) {
    d().vkFreeMemory(device_, t.staging_memory, nullptr);
  }
  if (t.image != VK_NULL_HANDLE) {
    d().vkDestroyImage(device_, t.image, nullptr);
  }
  if (t.memory != VK_NULL_HANDLE) {
    d().vkFreeMemory(device_, t.memory, nullptr);
  }
  t = Texture{};
}

}  // namespace homescreen
