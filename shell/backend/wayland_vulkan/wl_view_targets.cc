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

// Added views on wayland-vulkan (#964): a VkSurfaceKHR and swapchain per
// added view's wl_surface, presented through present_view_callback. View 0
// keeps its own path (PresentLayersImpl) and paces the engine.

#include "wayland_vulkan.h"

#include <algorithm>

#include "logging/logging.h"

namespace {

const auto& d() {
  return vk::detail::defaultDispatchLoaderDynamic;
}

// How long one acquire may wait for the compositor to release an image. A
// timeout skips the view's frame; it does not stall the others for longer.
constexpr uint64_t kViewAcquireTimeoutNs = 100'000'000;

#if BUILD_COMPOSITOR
// MAILBOX, else IMMEDIATE: neither waits on the surface's frame callback.
// FIFO only if the surface offers nothing else.
VkPresentModeKHR PickViewPresentMode(
    const std::vector<VkPresentModeKHR>& modes) {
  for (const VkPresentModeKHR want :
       {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR}) {
    if (std::find(modes.begin(), modes.end(), want) != modes.end()) {
      return want;
    }
  }
  return VK_PRESENT_MODE_FIFO_KHR;
}
#endif

}  // namespace

bool WaylandVulkanBackend::CreateViewSurface(
    [[maybe_unused]] const int64_t view_id,
    [[maybe_unused]] wl_surface* surface,
    [[maybe_unused]] const int32_t width,
    [[maybe_unused]] const int32_t height) {
#if BUILD_COMPOSITOR
  if (surface == nullptr || width <= 0 || height <= 0 ||
      device_ == VK_NULL_HANDLE) {
    return false;
  }
  auto target = std::make_unique<ViewTarget>();
  target->window = surface;
  target->width = static_cast<uint32_t>(width);
  target->height = static_cast<uint32_t>(height);

  VkWaylandSurfaceCreateInfoKHR info{};
  info.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR;
  info.display = wl_display_;
  info.surface = surface;
  if (d().vkCreateWaylandSurfaceKHR(instance_, &info, nullptr,
                                    &target->surface) != VK_SUCCESS) {
    ihs::log::error("[WaylandVulkanBackend] view {}: no VkSurfaceKHR", view_id);
    return false;
  }
  VkBool32 supported = VK_FALSE;
  d().vkGetPhysicalDeviceSurfaceSupportKHR(
      physical_device_, queue_family_index_, target->surface, &supported);
  if (supported != VK_TRUE) {
    ihs::log::error(
        "[WaylandVulkanBackend] view {}: the queue cannot present to its "
        "surface",
        view_id);
    d().vkDestroySurfaceKHR(instance_, target->surface, nullptr);
    return false;
  }
  ihs::log::info("[WaylandVulkanBackend] view {}: {}x{} surface", view_id,
                 width, height);
  std::scoped_lock lock(view_targets_mu_);
  if (auto it = view_targets_.find(view_id); it != view_targets_.end()) {
    DestroyViewTarget(*it->second);
  }
  view_targets_[view_id] = std::move(target);
  return true;
#else
  ihs::log::error(
      "[WaylandVulkanBackend] view {}: added views need BUILD_COMPOSITOR",
      view_id);
  return false;
#endif
}

void WaylandVulkanBackend::ResizeView([[maybe_unused]] const int64_t view_id,
                                      [[maybe_unused]] const int32_t width,
                                      [[maybe_unused]] const int32_t height) {
#if BUILD_COMPOSITOR
  if (width <= 0 || height <= 0) {
    return;
  }
  std::scoped_lock lock(view_targets_mu_);
  const auto it = view_targets_.find(view_id);
  if (it == view_targets_.end()) {
    return;
  }
  ViewTarget& t = *it->second;
  if (t.width != static_cast<uint32_t>(width) ||
      t.height != static_cast<uint32_t>(height)) {
    t.width = static_cast<uint32_t>(width);
    t.height = static_cast<uint32_t>(height);
    t.rebuild = true;  // the raster thread rebuilds at the next present
  }
#endif
}

void WaylandVulkanBackend::DestroyViewSurface(
    [[maybe_unused]] const int64_t view_id) {
#if BUILD_COMPOSITOR
  std::unique_ptr<ViewTarget> target;
  {
    std::scoped_lock lock(view_targets_mu_);
    const auto it = view_targets_.find(view_id);
    if (it == view_targets_.end()) {
      return;
    }
    target = std::move(it->second);
    view_targets_.erase(it);
  }
  // Out of the map, so no present can reach it; its wl_surface is still
  // alive (the window destroys it after this).
  DestroyViewTarget(*target);
#endif
}

#if BUILD_COMPOSITOR

bool WaylandVulkanBackend::PresentView(const FlutterPresentViewInfo* info) {
  auto* b = static_cast<WaylandVulkanBackend*>(info->user_data);
  if (info->view_id == 0) {
    return b->PresentLayersImpl(info->layers, info->layers_count);
  }
  std::scoped_lock lock(b->view_targets_mu_);
  const auto it = b->view_targets_.find(info->view_id);
  if (it == b->view_targets_.end()) {
    // Its window is gone (or going); the engine has a frame in flight for it.
    return true;
  }
  return b->PresentAddedView(*it->second, info->layers, info->layers_count);
}

bool WaylandVulkanBackend::BuildViewSwapchain(ViewTarget& t) {
  ReleaseViewSwapchain(t);
  t.rebuild = false;

  VkSurfaceCapabilitiesKHR caps{};
  if (d().vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device_, t.surface,
                                                    &caps) != VK_SUCCESS) {
    return false;
  }
  if ((caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0) {
    ihs::log::error(
        "[WaylandVulkanBackend] an added view's surface cannot be a blit "
        "destination");
    return false;
  }
  uint32_t count = 0;
  d().vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_, t.surface, &count,
                                           nullptr);
  std::vector<VkSurfaceFormatKHR> formats(count);
  if (count == 0 ||
      d().vkGetPhysicalDeviceSurfaceFormatsKHR(
          physical_device_, t.surface, &count, formats.data()) != VK_SUCCESS) {
    return false;
  }
  VkSurfaceFormatKHR format = formats[0];
  for (const auto& f : formats) {
    if (f.format == VK_FORMAT_B8G8R8A8_UNORM &&
        f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
      format = f;
      break;
    }
  }
  d().vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, t.surface,
                                                &count, nullptr);
  std::vector<VkPresentModeKHR> modes(count);
  d().vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, t.surface,
                                                &count, modes.data());
  const VkPresentModeKHR mode = PickViewPresentMode(modes);

  VkExtent2D extent = caps.currentExtent;
  if (extent.width == UINT32_MAX) {
    extent.width = std::clamp(t.width, caps.minImageExtent.width,
                              caps.maxImageExtent.width);
    extent.height = std::clamp(t.height, caps.minImageExtent.height,
                               caps.maxImageExtent.height);
  }
  uint32_t images = caps.minImageCount + 1;
  if (caps.maxImageCount != 0) {
    images = std::min(images, caps.maxImageCount);
  }

  VkSwapchainCreateInfoKHR info{};
  info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
  info.surface = t.surface;
  info.minImageCount = images;
  info.imageFormat = format.format;
  info.imageColorSpace = format.colorSpace;
  info.imageExtent = extent;
  info.imageArrayLayers = 1;
  info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  info.preTransform = caps.currentTransform;
  info.compositeAlpha =
      (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) != 0
          ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
          : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
  info.presentMode = mode;
  info.clipped = VK_TRUE;
  if (d().vkCreateSwapchainKHR(device_, &info, nullptr, &t.swapchain) !=
      VK_SUCCESS) {
    t.swapchain = VK_NULL_HANDLE;
    ihs::log::error("[WaylandVulkanBackend] an added view's swapchain failed");
    return false;
  }
  t.extent = extent;
  d().vkGetSwapchainImagesKHR(device_, t.swapchain, &count, nullptr);
  t.images.resize(count);
  d().vkGetSwapchainImagesKHR(device_, t.swapchain, &count, t.images.data());

  VkCommandPoolCreateInfo pool_info{};
  pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pool_info.queueFamilyIndex = queue_family_index_;
  if (d().vkCreateCommandPool(device_, &pool_info, nullptr, &t.pool) !=
      VK_SUCCESS) {
    ReleaseViewSwapchain(t);
    return false;
  }
  t.slots.resize(t.images.size());
  std::vector<VkCommandBuffer> cmds(t.slots.size());
  VkCommandBufferAllocateInfo alloc{};
  alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  alloc.commandPool = t.pool;
  alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  alloc.commandBufferCount = static_cast<uint32_t>(cmds.size());
  VkFenceCreateInfo fence_info{};
  fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
  VkSemaphoreCreateInfo sem_info{};
  sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
  bool ok =
      d().vkAllocateCommandBuffers(device_, &alloc, cmds.data()) == VK_SUCCESS;
  for (size_t i = 0; ok && i < t.slots.size(); ++i) {
    t.slots[i].cmd_buffer = cmds[i];
    ok = d().vkCreateFence(device_, &fence_info, nullptr,
                           &t.slots[i].in_flight) == VK_SUCCESS &&
         d().vkCreateSemaphore(device_, &sem_info, nullptr,
                               &t.slots[i].image_available) == VK_SUCCESS;
  }
  t.render_finished.assign(t.images.size(), VK_NULL_HANDLE);
  for (auto& sem : t.render_finished) {
    ok = ok &&
         d().vkCreateSemaphore(device_, &sem_info, nullptr, &sem) == VK_SUCCESS;
  }
  if (!ok) {
    ReleaseViewSwapchain(t);
    return false;
  }
  t.frame = 0;
  ihs::log::info(
      "[WaylandVulkanBackend] added view swapchain {}x{}, {} images, present "
      "mode {}",
      extent.width, extent.height, t.images.size(), static_cast<int>(mode));
  return true;
}

void WaylandVulkanBackend::ReleaseViewSwapchain(ViewTarget& t) {
  if (t.swapchain == VK_NULL_HANDLE && t.pool == VK_NULL_HANDLE) {
    return;
  }
  // Present has no fence: idle the queue so no present still reads an image
  // or waits a semaphore freed below.
  {
    std::lock_guard<std::mutex> queue_lock(queue_mutex_);
    d().vkQueueWaitIdle(queue_);
  }
  for (auto& s : t.slots) {
    if (s.image_available != VK_NULL_HANDLE) {
      d().vkDestroySemaphore(device_, s.image_available, nullptr);
    }
    if (s.in_flight != VK_NULL_HANDLE) {
      d().vkDestroyFence(device_, s.in_flight, nullptr);
    }
  }
  t.slots.clear();
  for (auto sem : t.render_finished) {
    if (sem != VK_NULL_HANDLE) {
      d().vkDestroySemaphore(device_, sem, nullptr);
    }
  }
  t.render_finished.clear();
  if (t.pool != VK_NULL_HANDLE) {
    d().vkDestroyCommandPool(device_, t.pool, nullptr);
    t.pool = VK_NULL_HANDLE;
  }
  t.images.clear();
  if (t.swapchain != VK_NULL_HANDLE) {
    d().vkDestroySwapchainKHR(device_, t.swapchain, nullptr);
    t.swapchain = VK_NULL_HANDLE;
  }
}

void WaylandVulkanBackend::DestroyViewTarget(ViewTarget& t) {
  ReleaseViewSwapchain(t);
  if (t.surface != VK_NULL_HANDLE) {
    d().vkDestroySurfaceKHR(instance_, t.surface, nullptr);
    t.surface = VK_NULL_HANDLE;
  }
}

void WaylandVulkanBackend::DestroyViewTargets() {
  std::scoped_lock lock(view_targets_mu_);
  for (auto& [id, target] : view_targets_) {
    DestroyViewTarget(*target);
  }
  view_targets_.clear();
}

bool WaylandVulkanBackend::PresentAddedView(ViewTarget& t,
                                            const FlutterLayer** layers,
                                            const size_t count) {
  // A failed build or acquire skips this view's frame and returns true: the
  // engine would only log an error for it, and view 0 is unaffected.
  if ((t.rebuild || t.swapchain == VK_NULL_HANDLE) && !BuildViewSwapchain(t)) {
    return true;
  }
  const FrameSlot& slot = t.slots[t.frame % t.slots.size()];
  if (d().vkWaitForFences(device_, 1, &slot.in_flight, VK_TRUE,
                          kViewAcquireTimeoutNs) != VK_SUCCESS) {
    return true;
  }
  uint32_t index = 0;
  const VkResult acquired =
      d().vkAcquireNextImageKHR(device_, t.swapchain, kViewAcquireTimeoutNs,
                                slot.image_available, VK_NULL_HANDLE, &index);
  if (acquired == VK_SUBOPTIMAL_KHR || acquired == VK_ERROR_OUT_OF_DATE_KHR) {
    t.rebuild = true;
  }
  if (acquired != VK_SUCCESS && acquired != VK_SUBOPTIMAL_KHR) {
    return true;
  }
  d().vkResetFences(device_, 1, &slot.in_flight);
  VkImage dst = t.images[index];
  VkCommandBuffer cmd = slot.cmd_buffer;
  d().vkResetCommandBuffer(cmd, 0);
  VkCommandBufferBeginInfo begin{};
  begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  d().vkBeginCommandBuffer(cmd, &begin);

  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = dst;
  barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  d().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &barrier);
  for (size_t i = 0; i < count; ++i) {
    const FlutterLayer* layer = layers[i];
    if (layer == nullptr) {
      continue;
    }
    if (layer->type == kFlutterLayerContentTypeBackingStore &&
        layer->backing_store != nullptr) {
      auto* baton =
          static_cast<VulkanStoreBaton*>(layer->backing_store->user_data);
      if (baton == nullptr || !baton->store) {
        continue;
      }
      BlitStoreToSwapchain(cmd, *baton->store, dst,
                           static_cast<int32_t>(layer->offset.x),
                           static_cast<int32_t>(layer->offset.y),
                           static_cast<int32_t>(layer->size.width),
                           static_cast<int32_t>(layer->size.height));
    } else if (layer->type == kFlutterLayerContentTypePlatformView &&
               !t.warned_platform_view) {
      t.warned_platform_view = true;
      ihs::log::warn(
          "[WaylandVulkanBackend] platform views are drawn in view 0 only "
          "(#965); this view's are left out");
    }
  }
  barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
  d().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr,
                           0, nullptr, 1, &barrier);
  d().vkEndCommandBuffer(cmd);

  const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
  VkSemaphore render_finished = t.render_finished[index];
  VkSubmitInfo submit{};
  submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit.waitSemaphoreCount = 1;
  submit.pWaitSemaphores = &slot.image_available;
  submit.pWaitDstStageMask = &wait_stage;
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &cmd;
  submit.signalSemaphoreCount = 1;
  submit.pSignalSemaphores = &render_finished;
  VkPresentInfoKHR present{};
  present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
  present.waitSemaphoreCount = 1;
  present.pWaitSemaphores = &render_finished;
  present.swapchainCount = 1;
  present.pSwapchains = &t.swapchain;
  present.pImageIndices = &index;
  VkResult result;
  {
    std::lock_guard<std::mutex> queue_lock(queue_mutex_);
    if (d().vkQueueSubmit(queue_, 1, &submit, slot.in_flight) != VK_SUCCESS) {
      // The acquire semaphore is now signaled with nothing to wait on it:
      // build afresh rather than reuse it.
      t.rebuild = true;
      return true;
    }
    result = d().vkQueuePresentKHR(queue_, &present);
  }
  if (result == VK_SUBOPTIMAL_KHR || result == VK_ERROR_OUT_OF_DATE_KHR) {
    t.rebuild = true;
  }
  ++t.frame;
  return true;
}

#endif  // BUILD_COMPOSITOR
