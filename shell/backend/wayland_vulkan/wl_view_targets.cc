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
#include <array>
#include <ctime>
#include <string>
#include <utility>
#include <vector>

#include "logging/logging.h"
#include "swapchain_extent.h"
#include "wl_layer_compositor.h"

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
  if (!uses_compositor_) {
    ihs::log::error(
        "[WaylandVulkanBackend] view {}: added views need the compositor, and "
        "this run presents through the root surface (--wayland-compositor)",
        view_id);
    return false;
  }
  if (surface == nullptr || width <= 0 || height <= 0 ||
      device_ == VK_NULL_HANDLE) {
    return false;
  }
  auto target = std::make_unique<ViewTarget>();
  target->view_id = view_id;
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
  // A color attachment too, when the surface allows: a frame with a platform
  // view is blended into the image by a render pass (#965).
  const bool attach =
      (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0;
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

  VkPhysicalDeviceProperties device_properties{};
  d().vkGetPhysicalDeviceProperties(physical_device_, &device_properties);
  const VkExtent2D extent =
      wl_vulkan::SwapchainExtent(caps, {t.width, t.height}, device_properties);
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
  info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    (attach ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0U);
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
  if (t.compositor && t.format != format.format) {
    // Its pipeline is for the old format; the next platform-view frame
    // builds one for this.
    t.compositor.reset();
    t.compositor_failed = false;
  }
  t.format = format.format;
  for (VkImage image : t.images) {
    if (!attach) {
      break;
    }
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    if (d().vkCreateImageView(device_, &vi, nullptr, &view) != VK_SUCCESS) {
      // No views, no blending: platform views are left out of this view.
      for (VkImageView v : t.views) {
        d().vkDestroyImageView(device_, v, nullptr);
      }
      t.views.clear();
      break;
    }
    t.views.push_back(view);
  }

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
  t.slot_waits.assign(t.slots.size(), {});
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
  // The compositor's framebuffers name the image views freed below.
  if (t.compositor) {
    t.compositor->ClearFramebuffers();
  }
  for (VkImageView v : t.views) {
    d().vkDestroyImageView(device_, v, nullptr);
  }
  t.views.clear();
  for (auto& waits : t.slot_waits) {
    for (VkSemaphore sem : waits) {
      d().vkDestroySemaphore(device_, sem, nullptr);
    }
  }
  t.slot_waits.clear();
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
  // The queue is idle (ReleaseViewSwapchain waited for it).
  t.compositor.reset();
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

namespace {

// An added view's platform-view frames, reported at its present (#965). The
// host gives this surface no presentation feedback, so the present is the
// best time there is; the commit is keyed apart from view 0's serials.
void ReportViewPresented(PresentationTracker& tracker,
                         uint64_t& serial,
                         const bool presented) {
  if (!presented) {
    tracker.Discard();
    return;
  }
  const uint64_t key = (uint64_t{1} << 63U) | ++serial;
  tracker.Commit(key);
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  PresentationTime now;
  now.ust_ns = static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
               static_cast<uint64_t>(ts.tv_nsec);
  // Early: the present is not proof the GPU is done with the producers'
  // buffers; their release fences say when it is.
  tracker.PresentedEarly(key, now);
}

}  // namespace

bool WaylandVulkanBackend::PresentAddedView(ViewTarget& t,
                                            const FlutterLayer** layers,
                                            const size_t count) {
  // A failed build or acquire skips this view's frame and returns true: the
  // engine would only log an error for it, and view 0 is unaffected.
  if ((t.rebuild || t.swapchain == VK_NULL_HANDLE) && !BuildViewSwapchain(t)) {
    return true;
  }
  const size_t slot_index = t.frame % t.slots.size();
  const FrameSlot& slot = t.slots[slot_index];
  if (d().vkWaitForFences(device_, 1, &slot.in_flight, VK_TRUE,
                          kViewAcquireTimeoutNs) != VK_SUCCESS) {
    return true;
  }
  // The submit that waited these is done.
  for (VkSemaphore sem : t.slot_waits[slot_index]) {
    d().vkDestroySemaphore(device_, sem, nullptr);
  }
  t.slot_waits[slot_index].clear();
  t.presentation->Discard();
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

  bool has_platform_view = false;
  for (size_t i = 0; i < count; ++i) {
    if (layers[i] != nullptr &&
        layers[i]->type == kFlutterLayerContentTypePlatformView &&
        layers[i]->platform_view != nullptr) {
      has_platform_view = true;
      break;
    }
  }
  // Built once, at the first frame that needs it; a failure is not retried
  // every frame.
  if (has_platform_view && !t.compositor && !t.compositor_failed &&
      !t.views.empty()) {
    std::string err;
    t.compositor = wl_vulkan::LayerCompositor::Create(
        device_, t.format, err, wl_vulkan::LayerCompositor::ContentMode::kClear,
        physical_device_);
    if (!t.compositor) {
      t.compositor_failed = true;
      ihs::log::warn(
          "[WaylandVulkanBackend] an added view's layer compositor is "
          "unavailable ({}); its platform views are left out",
          err);
    }
  }
  const bool blend = has_platform_view && t.compositor && !t.views.empty();
  if (has_platform_view && !blend && !t.warned_platform_view) {
    t.warned_platform_view = true;
    ihs::log::warn(
        "[WaylandVulkanBackend] an added view's surface cannot be drawn "
        "into by a render pass; its platform views are left out");
  }

  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = dst;
  barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  bool ok = true;
  if (blend) {
    // As view 0's blend: the whole stack, platform views included, drawn
    // into the image by this view's compositor. Its producers' acquire
    // fences and release fence ride this submit.
    ReapDeferredDestroys();
    frame_acquire_waits_.clear();
    frame_pv_surfaces_.clear();
    ok = CompositeLayersBlend(cmd, layers, count, t.views[index],
                              t.extent.width, t.extent.height, t.frame,
                              *t.compositor, *t.presentation,
                              /*primary=*/false);
    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    d().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &barrier);
  } else {
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    d().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &barrier);
    for (size_t i = 0; i < count; ++i) {
      const FlutterLayer* layer = layers[i];
      if (layer == nullptr ||
          layer->type != kFlutterLayerContentTypeBackingStore ||
          layer->backing_store == nullptr) {
        continue;
      }
      auto* baton =
          static_cast<VulkanStoreBaton*>(layer->backing_store->user_data);
      if (baton == nullptr || !baton->store) {
        continue;
      }
      BlitStoreToSwapchain(cmd, *baton->store, dst, t.extent,
                           static_cast<int32_t>(layer->offset.x),
                           static_cast<int32_t>(layer->offset.y),
                           static_cast<int32_t>(layer->size.width),
                           static_cast<int32_t>(layer->size.height));
    }
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    d().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &barrier);
  }
  d().vkEndCommandBuffer(cmd);

  // The first write to the acquired image: the render pass, or the blit.
  std::vector<VkSemaphore> wait_sems = {slot.image_available};
  std::vector<VkPipelineStageFlags> wait_stages = {
      blend ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
            : VK_PIPELINE_STAGE_TRANSFER_BIT};
  if (blend) {
    for (VkSemaphore sem : frame_acquire_waits_) {
      wait_sems.push_back(sem);
      wait_stages.push_back(VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                            VK_PIPELINE_STAGE_TRANSFER_BIT);
    }
  }
  VkSemaphore render_finished = t.render_finished[index];
  std::array<VkSemaphore, 2> signal_sems = {render_finished, release_sem_};
  const bool signal_release =
      blend && !frame_pv_surfaces_.empty() && release_sem_ != VK_NULL_HANDLE;
  VkSubmitInfo submit{};
  submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit.waitSemaphoreCount = static_cast<uint32_t>(wait_sems.size());
  submit.pWaitSemaphores = wait_sems.data();
  submit.pWaitDstStageMask = wait_stages.data();
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &cmd;
  submit.signalSemaphoreCount = signal_release ? 2 : 1;
  submit.pSignalSemaphores = signal_sems.data();
  VkPresentInfoKHR present{};
  present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
  present.waitSemaphoreCount = 1;
  present.pWaitSemaphores = &render_finished;
  present.swapchainCount = 1;
  present.pSwapchains = &t.swapchain;
  present.pImageIndices = &index;
  VkResult result;
  int release_fd = -1;
  bool submitted = false;
  // Before the present, whose commit it binds to (Mesa's WSI commits inside
  // vkQueuePresentKHR): this view's display's clock (#966).
  if (vsync_ != nullptr) {
    vsync_->RequestViewFeedback(t.window, t.view_id);
  }
  {
    std::lock_guard<std::mutex> queue_lock(queue_mutex_);
    submitted =
        d().vkQueueSubmit(queue_, 1, &submit, slot.in_flight) == VK_SUCCESS;
    if (submitted && signal_release) {
      release_fd = ExportReleaseFence();
    }
    result =
        submitted ? d().vkQueuePresentKHR(queue_, &present) : VK_ERROR_UNKNOWN;
  }
  if (blend) {
    // The release fence (or -1, when the submit failed) to each platform
    // view drawn; the acquire semaphores are freed at this slot's next use.
    PublishReleaseFences(release_fd);
    t.slot_waits[slot_index] = std::move(frame_acquire_waits_);
    frame_acquire_waits_.clear();
  }
  if (!submitted) {
    // The acquire semaphore is now signaled with nothing to wait on it:
    // build afresh rather than reuse it.
    t.presentation->Discard();
    t.rebuild = true;
    return true;
  }
  const bool presented = result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
  if (result == VK_SUBOPTIMAL_KHR || result == VK_ERROR_OUT_OF_DATE_KHR) {
    t.rebuild = true;
  }
  ReportViewPresented(*t.presentation, t.presentation_serial, presented);
  ++t.frame;
  return ok;
}

#endif  // BUILD_COMPOSITOR
