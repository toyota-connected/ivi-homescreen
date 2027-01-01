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

// vulkan.hpp's dynamic dispatcher is used here too; the single storage
// definition lives in device_caps.cc (linked alongside this TU).
#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include <type_traits>
#include <vulkan/vulkan.hpp>

#include "libflutter_engine.h"
#include "vulkan_drm_backend.h"

#include <drm_fourcc.h>
#include <drm_mode.h>  // DRM_MODE_ROTATE_*
#include <fcntl.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include <ctime>

#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/posix/stream_descriptor.hpp>

#include <drm-cxx/core/device.hpp>
#include <drm-cxx/scene/external_dma_buf_pool.hpp>
#include <drm-cxx/scene/external_dma_buf_source.hpp>
#include <drm-cxx/scene/layer_desc.hpp>
#include <drm-cxx/scene/layer_handle.hpp>
#include <drm-cxx/scene/layer_scene.hpp>
#include <drm-cxx/sync/fence.hpp>

#include "backend/common/flip_arm.h"
#include "backend/common/flip_grace.h"
#include "backend/common/late_frame_catch_up.h"
#include "backend/common/repaint_window.h"
#include "backend/common/scanout_layout.h"
#include "backend/common/slow_impeller_driver.h"
#include "backend/common/sync_file_time.h"
#include "backend/drm_kms_egl/drm_cursor.h"
#include "backend/drm_kms_egl/scene_layer_source_vk.h"
#include "shutdown_guard.h"
#include "view/paint_region.h"
#if BUILD_HUD
#include "backend/hud/vulkan_hud.h"
#endif
#include "backend/drm_kms_egl/drm_session.h"
#include "backend/drm_kms_vulkan/device_caps.h"
#include "backend/drm_kms_vulkan/drm_scanout_target.h"
#include "backend/drm_kms_vulkan/modifier_format.h"
#include "backend/drm_kms_vulkan/rotation_caps.h"
#include "backend/drm_kms_vulkan/vulkan_backing_store.h"
#include "engine.h"
#include "engine_switches.h"
#include "logging.h"
#include "shell/platform/homescreen/flutter_desktop_engine_state.h"
#include "shell/platform/homescreen/flutter_desktop_texture_registrar.h"
#include "task_runner.h"
#include "view/display_rotation.h"
#include "view/layer_scanout.h"
#include "view/platform_view_geometry.h"
#include "view/presentation.h"
#include "vsync/frame_clock.h"

// The frame clock's hook has to be in the production build, not only in the
// unit tests: a hook a test can see and the shell cannot reports no clock, with
// nothing failing. Taking the member's address names the class that declares
// it, so this fails to compile when the override is missing here.
static_assert(!std::is_same_v<decltype(&VulkanDrmBackend::FrameClockSource),
                              decltype(&Backend::FrameClockSource)>,
              "VulkanDrmBackend must override FrameClockSource in every build");

static_assert(kDrmRotate0 == DRM_MODE_ROTATE_0 &&
                  kDrmRotate90 == DRM_MODE_ROTATE_90 &&
                  kDrmRotate180 == DRM_MODE_ROTATE_180 &&
                  kDrmRotate270 == DRM_MODE_ROTATE_270 &&
                  kDrmReflectX == DRM_MODE_REFLECT_X,
              "layer_scanout.h rotation bits must match the kernel's");

namespace {

// Accessor for the dynamic dispatcher (storage in device_caps.cc). A function
// rather than a namespace-scope reference so there is no static-init-order
// dependency on that other TU's global.
const auto& d() {
  return vk::detail::defaultDispatchLoaderDynamic;
}

// The version the instance asks for. A device is used no further than that,
// whatever it supports.
constexpr uint32_t kInstanceApiVersion = VK_API_VERSION_1_1;

// The Vulkan version usable on @physical_device under this instance.
uint32_t UsableApiVersion(VkPhysicalDevice physical_device) {
  VkPhysicalDeviceProperties props{};
  d().vkGetPhysicalDeviceProperties(physical_device, &props);
  return std::min(props.apiVersion, kInstanceApiVersion);
}

// Owns a file descriptor for the rest of its scope.
//
// The scanout barrier hands back an owned sync_file on every explicit-sync
// frame, and each of the present path's exits owes it a close --- including the
// two early returns taken while the presenting layer is still being created.
// drm::sync::SyncFence cannot serve here: import_fd() dups, so handing the fd
// to it leaves the original this side's problem.
class ScopedFd {
 public:
  explicit ScopedFd(const int fd = -1) noexcept : fd_(fd) {}
  ~ScopedFd() { reset(); }

  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;
  ScopedFd(ScopedFd&&) = delete;
  ScopedFd& operator=(ScopedFd&&) = delete;

  [[nodiscard]] int get() const noexcept { return fd_; }
  void reset(const int fd = -1) noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = fd;
  }

 private:
  int fd_{-1};
};

// Device extensions required for zero-copy dma-buf scanout and explicit
// synchronization. Most dependencies of VK_EXT_image_drm_format_modifier
// (bind_memory2, get_memory_requirements2, sampler_ycbcr_conversion,
// get_physical_device_properties2) are core in Vulkan 1.1, which the instance
// targets, so they are not listed. VK_KHR_image_format_list is the exception:
// it went core in 1.2, not 1.1, so under this instance it has to be asked for
// by name. Leaving it out is what validation reports as "Missing extension
// required by the device extension VK_EXT_image_drm_format_modifier" -- the
// device is created anyway and the modifier path appears to work, so nothing
// short of a validation run says otherwise.
// A commit that failed because master is gone, however the error was built.
//
// Deliberately not `ec == std::errc::permission_denied` alone: that relies on
// the error_code carrying a category the standard knows how to compare, and a
// commit failure here has come back as a plain EACCES value that the
// equivalence test did not match. Test the value as well -- EACCES is the
// revoke, EPERM is the same thing from a driver that reports it differently.
[[nodiscard]] bool IsMasterRevoked(const std::error_code& ec) {
  return ec == std::errc::permission_denied ||
         ec == std::errc::operation_not_permitted || ec.value() == EACCES ||
         ec.value() == EPERM;
}

// Khronos-assigned vendor ID of VeriSilicon (Vivante GPUs, as on the i.MX 8M
// Plus). Its proprietary driver reports driverID MESA_RADV, so the vendor ID
// is the reliable way to tell it apart.
constexpr uint32_t kVendorIdVsi = 0x10002;  // VK_VENDOR_ID_VSI

constexpr std::array<const char*, 7> kRequiredDeviceExtensions = {
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
    VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
    VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,
};

// Enabled when the device has it, never required. This array is both the
// device filter and the enable list, so a name in it costs a device that
// lacks it -- and nothing here spends synchronization2: the shell issues
// v1 barriers throughout, and neither Impeller nor Skia references it in
// the engine. It is carried for a plugin, and platform_view.h already tells
// a plugin to fall back when an extension is absent.
constexpr const char* kOptionalDeviceExtensions[] = {
    VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
};

bool HasExt(const std::vector<VkExtensionProperties>& exts, const char* name) {
  for (const auto& [extensionName, specVersion] : exts) {
    if (std::strcmp(extensionName, name) == 0) {
      return true;
    }
  }
  return false;
}

bool LooksLikeSoftware(const char* name) {
  return std::strstr(name, "llvmpipe") != nullptr ||
         std::strstr(name, "lavapipe") != nullptr ||
         std::strstr(name, "SwiftShader") != nullptr;
}

VKAPI_ATTR VkBool32 VKAPI_CALL
DebugUtilsCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                   VkDebugUtilsMessageTypeFlagsEXT /*types*/,
                   const VkDebugUtilsMessengerCallbackDataEXT* data,
                   void* /*user_data*/) {
  const char* msg = data && data->pMessage ? data->pMessage : "";
  // VUID-VkImageCreateInfo-pNext-00990 on a dma-buf import, from a driver
  // that misreports DMA_BUF's compatibility: explained once when the import
  // found it (DmaBufCompatibilityMisreported), and not ours to fix.
  constexpr int32_t kImageExternalHandleTypesId = 0x466ca6a5;
  if (data != nullptr && data->messageIdNumber == kImageExternalHandleTypesId &&
      std::strstr(msg, "DMA_BUF") != nullptr &&
      drm_kms_vulkan::DmaBufCompatibilityMisreported()) {
    return VK_FALSE;
  }
  if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
    ihs::log::error("[vulkan] {}", msg);
  } else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
    ihs::log::warn("[vulkan] {}", msg);
  } else {
    ihs::log::debug("[vulkan] {}", msg);
  }
  return VK_FALSE;
}

// Matches FlutterVulkanInstanceProcAddressCallback: the instance handle is an
// opaque void* (FlutterVulkanInstanceHandle), cast back to VkInstance here.
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
PluginInstanceProcAddr(VkInstance instance, const char* procname) {
  // Keep the caller on this resolver if it re-resolves the entry point itself:
  // handing back the raw loader here would take every later lookup off the
  // interposed path.
  if (procname != nullptr &&
      std::strcmp(procname, "vkGetInstanceProcAddr") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(&PluginInstanceProcAddr);
  }
  if (auto* interposed = ihs::vulkan::QueueInterposer::Interpose(
          instance, procname, d().vkGetInstanceProcAddr)) {
    return interposed;
  }
  return d().vkGetInstanceProcAddr(instance, procname);
}

void* GetInstanceProcAddressCallback(void* /*user_data*/,
                                     void* instance,
                                     const char* procname) {
  // The engine bootstraps once: the only name it asks this callback for is
  // vkGetInstanceProcAddr, and it resolves everything else -- vkQueueSubmit
  // included -- through whatever comes back. Handing out the raw loader there
  // puts every later lookup on the plain loader, which is how the wayland
  // backend's queue lock ended up covering its own calls and nothing else
  // (#629).
  return reinterpret_cast<void*>(
      PluginInstanceProcAddr(static_cast<VkInstance>(instance), procname));
}

// Build a whole-color-aspect image-memory barrier.
VkImageMemoryBarrier ColorBarrier(VkImage image,
                                  VkImageLayout old_layout,
                                  VkImageLayout new_layout,
                                  VkAccessFlags src_access,
                                  VkAccessFlags dst_access) {
  VkImageMemoryBarrier b{};
  b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  b.oldLayout = old_layout;
  b.newLayout = new_layout;
  b.srcAccessMask = src_access;
  b.dstAccessMask = dst_access;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = image;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  return b;
}

// Record and submit one image-memory barrier on `queue`, blocking on `fence`
// until the GPU has executed it. Used to walk a backing-store image between the
// layout the Flutter Vulkan renderer leaves it in (COLOR_ATTACHMENT_OPTIMAL)
// and a flushed layout whose writes are visible to the KMS scanout engine.
// Record @p record into a one-shot command buffer, submit it, and block until
// it retires. The CPU-fence scanout path needs more than a bare barrier in that
// buffer (the platform-view blend goes there too), so the recording is the
// caller's to supply.
template <typename Record>
void SubmitOneShot(
    VkDevice device,
    VkCommandPool pool,
    VkFence fence,
    VkQueue queue,
    std::mutex& queue_mutex,
    Record&& record,
    const std::vector<VkSemaphore>& waits = {},
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) {
  VkCommandBufferAllocateInfo cbai{};
  cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cbai.commandPool = pool;
  cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cbai.commandBufferCount = 1;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  if (d().vkAllocateCommandBuffers(device, &cbai, &cmd) != VK_SUCCESS) {
    return;
  }
  VkCommandBufferBeginInfo bi{};
  bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  d().vkBeginCommandBuffer(cmd, &bi);
  record(cmd);
  d().vkEndCommandBuffer(cmd);

  const std::vector<VkPipelineStageFlags> wait_stages(waits.size(), wait_stage);
  VkSubmitInfo si{};
  si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  si.waitSemaphoreCount = static_cast<uint32_t>(waits.size());
  si.pWaitSemaphores = waits.empty() ? nullptr : waits.data();
  si.pWaitDstStageMask = waits.empty() ? nullptr : wait_stages.data();
  d().vkResetFences(device, 1, &fence);
  {
    // Only the submit: host access to a VkQueue needs external
    // synchronization, waiting on a fence does not, and holding the lock
    // across a GPU wait would stall every other submitter for its duration.
    const std::lock_guard<std::mutex> queue_lock(queue_mutex);
    d().vkQueueSubmit(queue, 1, &si, fence);
  }
  d().vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
  d().vkFreeCommandBuffers(device, pool, 1, &cmd);
}

void SubmitImageBarrier(VkDevice device,
                        VkCommandPool pool,
                        VkFence fence,
                        VkQueue queue,
                        std::mutex& queue_mutex,
                        const VkImageMemoryBarrier& barrier,
                        VkPipelineStageFlags src_stage,
                        VkPipelineStageFlags dst_stage) {
  SubmitOneShot(device, pool, fence, queue, queue_mutex,
                [&](VkCommandBuffer cmd) {
                  d().vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0,
                                           nullptr, 0, nullptr, 1, &barrier);
                });
}

// One layer, many buffers: a LayerBufferSource that owns a ring of
// ExternalDmaBufSource framebuffers (one per scanout buffer) and presents
// whichever slot the backend marks ready for the current frame. This lets the
// engine render into a free buffer while KMS scans another — the basis for
// tear-free, vsync-paced double/triple buffering on a single plane.
class VkScanoutRing final : public drm::scene::LayerBufferSource {
 public:
  // Import `store`'s dma-buf as a KMS framebuffer and append it as a ring slot.
  // Returns the new slot index, or nullopt if the framebuffer import failed.
  // @p expected_to_fail suppresses the error log for the setup probe, where a
  // refusal is a branch rather than a fault; the caller reports it instead.
  std::optional<size_t> AddSlot(const drm::Device& dev,
                                const drm_kms_vulkan::VulkanBackingStore& store,
                                uint32_t fourcc,
                                bool expected_to_fail = false) {
    std::vector<drm::scene::ExternalPlaneInfo> planes;
    for (const auto& pl : store.planes()) {
      drm::scene::ExternalPlaneInfo info{};
      info.fd = store.dma_buf_fd();
      info.offset = static_cast<uint32_t>(pl.offset);
      info.pitch = static_cast<uint32_t>(pl.pitch);
      planes.push_back(info);
    }
    // Import the FB with the buffer's ACTUAL modifier (LINEAR or a tiled AMD
    // swizzle), not a hard-coded LINEAR — drm-cxx forwards it verbatim to
    // drmModeAddFB2WithModifiers and the kernel validates the tiling. A tiled
    // layout is what amdgpu requires to scan out a 90/270-rotated plane.
    const uint64_t mod = store.modifier();
    auto src = drm::scene::ExternalDmaBufSource::create(
        dev, store.width(), store.height(), fourcc, mod, planes);
    if (!src) {
      const std::string detail = fmt::format(
          "[VulkanDrmBackend] framebuffer import ({}x{} fourcc=0x{:08x} "
          "mod=0x{:016x} planes={} offset={} pitch={}): {}",
          store.width(), store.height(), fourcc, mod, planes.size(),
          planes.empty() ? 0u : planes[0].offset,
          planes.empty() ? 0u : planes[0].pitch, src.error().message());
      if (expected_to_fail) {
        ihs::log::debug(detail);
      } else {
        ihs::log::error(detail);
      }
      return std::nullopt;
    }
    slots_.push_back(std::move(src.value()));
    return slots_.size() - 1;
  }

  void SetReady(const size_t slot) noexcept { ready_ = slot; }
  // Explicit-sync variant: stash a render-done fence on the ready slot's
  // source. The scene wires it to the plane's IN_FENCE_FD, so KMS waits on the
  // GPU instead of the raster thread CPU-blocking on the scanout barrier.
  void SetReady(const size_t slot, drm::sync::SyncFence acquire) noexcept {
    ready_ = slot;
    slots_[slot]->set_acquire_fence(std::move(acquire));
  }
  [[nodiscard]] size_t slot_count() const noexcept { return slots_.size(); }

  // ── LayerBufferSource — forwarded to the ready slot. ──────────────────────
  [[nodiscard]] drm::expected<drm::scene::AcquiredBuffer, std::error_code>
  acquire() override {
    last_acquired_ = ready_;
    return slots_[ready_]->acquire();
  }
  void release(drm::scene::AcquiredBuffer acquired) noexcept override {
    slots_[last_acquired_]->release(std::move(acquired));
  }
  [[nodiscard]] drm::scene::BindingModel binding_model()
      const noexcept override {
    return drm::scene::BindingModel::SceneSubmitsFbId;
  }
  [[nodiscard]] drm::scene::SourceFormat format() const noexcept override {
    return slots_.empty() ? drm::scene::SourceFormat{}
                          : slots_[ready_]->format();
  }
  void on_session_paused() noexcept override {
    for (auto& s : slots_) {
      s->on_session_paused();
    }
  }
  drm::expected<void, std::error_code> on_session_resumed(
      const drm::Device& new_dev) override {
    for (auto& s : slots_) {
      auto r = s->on_session_resumed(new_dev);
      if (!r) {
        return r;
      }
    }
    return {};
  }

 private:
  std::vector<std::unique_ptr<drm::scene::ExternalDmaBufSource>> slots_;
  size_t ready_ = 0;
  size_t last_acquired_ = 0;
};

// Block until one queued page-flip event drains from the DRM fd, pacing the
// caller to vblank. Bounded by a timeout so a missed event degrades to a
// dropped frame instead of a hang.
void WaitForFlip(const int drm_fd, drmEventContext& evctx) {
  struct pollfd pfd{drm_fd, POLLIN, 0};
  if (::poll(&pfd, 1, 100) > 0 && (pfd.revents & POLLIN) != 0) {
    drmHandleEvent(drm_fd, &evctx);
  }
}

// Whether the scanout layer of a committed frame landed on a plane that rotates
// by `rotation`. The startup check asks whether any plane on the CRTC can; this
// is the plane the allocator actually bound. A layer it composited instead is
// drawn unrotated, since composition does not rotate (#838), so that is said
// at error level rather than left to whoever looks at the screen.
bool RotationReachedPlane(const std::optional<drm::scene::LayerHandle>& layer,
                          const uint64_t rotation,
                          const drm::scene::CommitReport& report) {
  const std::string angle = drm_kms_vulkan::DescribeRotationBits(rotation);
  if (layer.has_value()) {
    for (const auto& p : report.placements) {
      if (!(p.handle == *layer)) {
        continue;
      }
      if (p.placement != drm::scene::LayerPlacement::AssignedToPlane) {
        ihs::log::error(
            "[VulkanDrmBackend] --drm-rotation dropped: the scanout layer was "
            "composited rather than placed on a plane, and composition does "
            "not rotate ({} requested); the picture is unrotated",
            angle);
        return false;
      }
      if (!drm_kms_vulkan::RotationSupported(p.plane_rotation_bits, rotation)) {
        ihs::log::error(
            "[VulkanDrmBackend] --drm-rotation dropped: plane {} took the "
            "scanout layer but offers only {} ({} requested)",
            p.plane_id,
            drm_kms_vulkan::DescribeRotationBits(p.plane_rotation_bits), angle);
        return false;
      }
      ihs::log::info("[VulkanDrmBackend] rotation {} on plane {}", angle,
                     p.plane_id);
      return true;
    }
  }
  ihs::log::error(
      "[VulkanDrmBackend] --drm-rotation unconfirmed: the commit report does "
      "not place the scanout layer ({} requested)",
      angle);
  return false;
}

// Why the display will not scan the setup probe's buffer out rotated by
// `rotation`, or empty when it will. A plane can offer the angle and still
// refuse it for the buffers the GPU can export: rockchip lists 90 on planes
// that rotate AFBC only. Only the kernel knows, so it is asked, with a
// test-only commit from a scene of its own; nothing reaches the display and the
// real scene learns nothing from it. Needs master, and is empty too when the
// answer cannot be had without it (the seat is switched away): the first commit
// is still checked then. @p taken are the planes other outputs hold.
std::string RotationRefusal(drm::Device& device,
                            const drm::scene::LayerScene::Config& config,
                            std::unique_ptr<VkScanoutRing> ring,
                            const uint32_t crtc_width,
                            const uint32_t crtc_height,
                            const uint64_t rotation,
                            const std::vector<uint32_t>& taken) {
  auto scene = drm::scene::LayerScene::create(device, config);
  if (!scene) {
    return "the test scene failed: " + scene.error().message();
  }
  (*scene)->set_external_reserved_planes(taken);
  drm::scene::LayerDesc desc;
  desc.source = std::move(ring);
  desc.display.dst_rect = {0, 0, crtc_width, crtc_height};
  desc.display.rotation = rotation;
  const auto layer = (*scene)->add_layer(std::move(desc));
  if (!layer) {
    return "the test layer failed: " + layer.error().message();
  }
  const auto report = (*scene)->test();
  if (!report) {
    return IsMasterRevoked(report.error())
               ? std::string{}
               : "the display refused it: " + report.error().message();
  }
  for (const auto& p : report->placements) {
    if (p.handle == *layer &&
        (p.placement != drm::scene::LayerPlacement::AssignedToPlane ||
         !drm_kms_vulkan::RotationSupported(p.plane_rotation_bits, rotation))) {
      return "no plane takes this buffer layout at that angle";
    }
  }
  return {};
}

}  // namespace

std::atomic<VulkanDrmBackend*> VulkanDrmBackend::s_active_{nullptr};

VulkanDrmBackend::VulkanDrmBackend(std::string drm_device,
                                   const bool enable_validation,
                                   homescreen::DrmSession* session,
                                   std::string mode_spec,
                                   std::string connector_name,
                                   const int rotation)
    : drm_device_(std::move(drm_device)),
      mode_spec_(std::move(mode_spec)),
      connector_name_(std::move(connector_name)),
      rotation_(rotation),
      enable_validation_(enable_validation),
      session_(session) {
  // Motion-to-photon (IVI_M2P_PROFILE): the flip path feeds RecordPresent and
  // DrmSeat feeds RecordInput, both marshaled onto the platform task runner.
  InitMotionToPhoton();
  s_active_.store(this, std::memory_order_release);
}

VulkanDrmBackend::~VulkanDrmBackend() {
  if (plane_claims_) {
    plane_claims_->Release(this);
  }
  // First: the session can outlive this backend, and its handlers call in.
  if (session_ != nullptr) {
    for (const auto id : session_handlers_) {
      session_->RemoveHandler(id);
    }
  }
  VulkanDrmBackend* self = this;
  s_active_.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
  // Cadence profile summary (no-op unless IVI_PROFILE / IVI_DRMVK_PROFILE ran).
  frame_profile_.LogSessionSummary("VulkanDrmBackend");
  // Anything holding Vulkan objects has to be freed while the device is still
  // alive, because Teardown() destroys it and members outlive this body. Wait
  // for the GPU first: the last frame's command buffer may still reference the
  // render pass and descriptors being freed just below. Under the queue lock:
  // a plugin producer may still be submitting.
  if (device_ != VK_NULL_HANDLE) {
    ihs::vulkan::QueueInterposer::DeviceWaitIdle(device_, d().vkDeviceWaitIdle);
  }
  // The additional outputs hold Vulkan objects on this device and commit on
  // this backend's fd: they go before either does. Every flip reader stops
  // first: an output draining its last flip reads the shared fd itself, and
  // an event it takes from under a reader leaves that reader blocked in
  // read() for good, and this destructor joining it. Then last first: an
  // output on another card can borrow the fd of the one added before it there.
  StopFlipReaders();
  // After a card was given up and taken again the one that owns the fd need
  // not be the first: the borrowers go before any owner.
  for (auto& o : extra_outputs_) {
    if (o->other_card_ && CardOwner(o->drm_device_) != o.get()) {
      o.reset();
    }
  }
  extra_outputs_.erase(
      std::remove(extra_outputs_.begin(), extra_outputs_.end(), nullptr),
      extra_outputs_.end());
  while (!extra_outputs_.empty()) {
    extra_outputs_.pop_back();
  }
#if BUILD_HUD
  // ~VulkanHud runs ImGui_ImplVulkan_Shutdown, which frees device memory.
  hud_.reset();
#endif
#if BUILD_COMPOSITOR
  // Frees a late dispose deferred that no present reaped. The device is idle.
  RunAllDeferredDestroys();
  // ~LayerCompositor destroys its render pass, pipelines, samplers, descriptor
  // pools and cached framebuffers/views. As a member it would otherwise be
  // destroyed after this body -- and so after Teardown() -- calling vkDestroy*
  // on a dead device.
  layer_compositor_.reset();
  turn_compositor_.reset();
#if BUILD_HUD
  hud_cursor_compositor_.reset();
#endif
  composited_cursor_.reset();
#endif
  // Tear the cursor down first: it commits on compositor_'s DRM device, so it
  // must not outlive it.
  cursor_.reset();
  // Drop master + scene + backing stores while the Vulkan device is still
  // alive (the stores free Vulkan resources in their destructors).
  compositor_.reset();
  Teardown();
}

std::shared_ptr<VulkanDrmBackend> VulkanDrmBackend::Create(
    const std::string& drm_device,
    const bool enable_validation,
    homescreen::DrmSession* session,
    drm::Device* shared_device,
    const std::string& mode_spec,
    const std::string& connector_name,
    const int rotation,
    const drm_config::TriState explicit_sync) {
  auto backend = std::shared_ptr<VulkanDrmBackend>(
      new VulkanDrmBackend(drm_device, enable_validation, session, mode_spec,
                           connector_name, rotation));
  backend->shared_device_ = shared_device;
  backend->explicit_sync_pref_ = explicit_sync;
  return FinishCreate(std::move(backend));
}

std::shared_ptr<VulkanDrmBackend> VulkanDrmBackend::Create(
    const int drm_fd,
    std::shared_ptr<void> fd_owner,
    const std::string& drm_device,
    const bool enable_validation,
    const std::string& mode_spec,
    const int rotation,
    const uint32_t connector_id,
    std::function<bool()> revoked,
    const drm_config::TriState explicit_sync) {
  if (drm_fd < 0) {
    ihs::log::critical("[VulkanDrmBackend] Create: invalid lease fd {}",
                       drm_fd);
    return nullptr;
  }
  // session is null by construction: on a lease the compositor owns the seat's
  // session, so there is no libseat session to pause/resume against. The
  // existing bring-up already tolerates a null session.
  // No connector name on this tier: the lease already fixed the connector by
  // id, and that outranks anything the operator named.
  auto backend = std::shared_ptr<VulkanDrmBackend>(new VulkanDrmBackend(
      drm_device, enable_validation, /*session=*/nullptr, mode_spec,
      /*connector_name=*/std::string(), rotation));
  backend->injected_fd_ = drm_fd;
  backend->fd_owner_ = std::move(fd_owner);
  // Set BEFORE FinishCreate: SetupCompositor runs inside it and is what pins
  // the connector.
  backend->lease_connector_id_ = connector_id;
  backend->lease_revoked_ = std::move(revoked);
  backend->explicit_sync_pref_ = explicit_sync;
  return FinishCreate(std::move(backend));
}

std::shared_ptr<VulkanDrmBackend> VulkanDrmBackend::FinishCreate(
    std::shared_ptr<VulkanDrmBackend> backend) {
  std::string err;
  if (!backend->BringUp(err)) {
    ihs::log::critical("[VulkanDrmBackend] init failed; refusing to start: {}",
                       err);
    return nullptr;
  }
  if (!backend->SetupCompositor(err)) {
    ihs::log::critical(
        "[VulkanDrmBackend] compositor setup failed; refusing to start: {}",
        err);
    return nullptr;
  }
  // Wire the session lifecycle now that the compositor exists, the way the EGL
  // backend does. DrmSeat installs its own pair for libinput separately.
  if (backend->session_ != nullptr) {
    VulkanDrmBackend* raw = backend.get();
    auto& ids = backend->session_handlers_;
    ids.push_back(backend->session_->AddPauseHandler(
        [raw]() { raw->OnSessionPaused(); }));
    // The session can hold other cards (#968): each output resumes on its
    // own card's.
    ids.push_back(backend->session_->AddResumeHandler(
        [raw](const std::string_view device, const int new_fd) {
          raw->OnSessionResumed(device, new_fd);
        }));
    // Log every connector uevent, as the EGL tier does, so a field trace
    // shows when a display changed under us. Nothing is acted on here: a
    // reconfigure reaches OnOutputReconfigured through the output provider,
    // and that compares the connector's mode with the one being driven (#765).
    const uint32_t our_connector = backend->scanout_connector_id_;
    ids.push_back(backend->session_->AddHotplugHandler(
        [our_connector](const drm::display::HotplugEvent& e) {
          const std::string id_str = e.connector_id
                                         ? std::to_string(*e.connector_id)
                                         : std::string("<unspecified>");
          const bool ours = e.connector_id && *e.connector_id == our_connector;
          ihs::log::info(
              "[VulkanDrmBackend] hotplug: devnode={} connector_id={}{}",
              e.devnode.empty() ? std::string_view{"<unknown>"} : e.devnode,
              id_str, ours ? " (active connector)" : "");
        }));
  }
  // Built here rather than when the task runner arrives, so it is never null on
  // a live backend -- a null one would make every tick a silent no-op, which a
  // test would read as "no stall detected".
  backend->BuildStallDetector();
  return backend;
}

bool VulkanDrmBackend::BringUp(std::string& refusal_reason) {
  try {
    VULKAN_HPP_DEFAULT_DISPATCHER.init();
  } catch (const std::exception& e) {
    refusal_reason = std::string(
                         "Vulkan loader not present (libvulkan could not be "
                         "opened): ") +
                     e.what();
    return false;
  }
  if (d().vkCreateInstance == nullptr) {
    refusal_reason = "Vulkan loader present but vkCreateInstance unresolved";
    return false;
  }

  if (!CreateInstance(refusal_reason)) {
    return false;
  }
  SetupDebugMessenger();
  if (!SelectPhysicalDevice(refusal_reason)) {
    return false;
  }
  if (!CreateLogicalDevice(refusal_reason)) {
    return false;
  }
  PopulateCaps();

  ihs::log::info(
      "[VulkanDrmBackend] device='{}' driver='{}' vendor=0x{:04x} "
      "device=0x{:04x} api={}.{}.{}",
      caps_.device_name, caps_.driver_name, caps_.vendor_id, caps_.device_id,
      VK_VERSION_MAJOR(caps_.api_version), VK_VERSION_MINOR(caps_.api_version),
      VK_VERSION_PATCH(caps_.api_version));
  ihs::log::info(
      "[VulkanDrmBackend] caps: drm_node={} timeline_sem={} sync2={} "
      "global_priority={} "
      "lazy_transient={} dedicated_transfer={} gfx_queues={} max_image_2d={}",
      caps_.has_physical_device_drm, caps_.has_timeline_semaphore,
      caps_.has_synchronization2, caps_.has_global_priority,
      caps_.has_lazy_transient, caps_.has_dedicated_transfer_queue,
      caps_.graphics_queue_count, caps_.max_image_2d);
  ihs::log::info(
      "[VulkanDrmBackend] graphics queue family {} created; scanout node '{}'",
      graphics_queue_family_, drm_device_);

  return true;
}

// ── Compositor (present path)
// ─────────────────────────────────────────────────

namespace {

constexpr uint32_t kStageWindow = 60;

// Whether the per-frame heartbeat is compiled in; see its use in the present
// path. Release builds drop it.
#ifdef NDEBUG
constexpr bool kHeartbeat = false;
#else
constexpr bool kHeartbeat = true;
#endif

uint64_t MonotonicNs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
         static_cast<uint64_t>(ts.tv_nsec);
}

// Where a present's wall time goes, in the same shape drm_kms_egl reports, so
// the two backends can be compared on one panel without converting anything.
// The interval counters next door say how often frames land; this says why.
struct StageProfile {
  uint64_t barrier_sum{0};
  uint64_t wait_sum{0};
  uint64_t commit_sum{0};
  uint64_t total_sum{0};
  uint64_t barrier_max{0};
  uint64_t wait_max{0};
  uint64_t commit_max{0};
  uint64_t total_max{0};
  uint32_t frames{0};

  void account(const uint64_t barrier,
               const uint64_t wait,
               const uint64_t commit,
               const uint64_t total) {
    barrier_sum += barrier;
    wait_sum += wait;
    commit_sum += commit;
    total_sum += total;
    barrier_max = std::max(barrier_max, barrier);
    wait_max = std::max(wait_max, wait);
    commit_max = std::max(commit_max, commit);
    total_max = std::max(total_max, total);
    ++frames;
  }

  void reset() { *this = StageProfile{}; }
};

}  // namespace

struct VulkanDrmBackend::CompositorState {
  explicit CompositorState(drm::Device d) : device(std::move(d)) {}

  // Stop the async flip reader: cancel the pending async_wait, release (not
  // close — the drm::Device owns the fd) and join. Idempotent.
  void StopFlipReader() {
    if (!flip_reader_running) {
      return;
    }
    if (flip_fd.has_value()) {
      std::error_code ec;
      flip_fd->cancel(ec);
      (void)flip_fd->release();
      flip_fd.reset();
    }
    flip_work.reset();
    if (flip_ioc) {
      flip_ioc->stop();
    }
    if (flip_thread.joinable()) {
      flip_thread.join();
    }
    flip_ioc.reset();
    flip_reader_running = false;
  }

  ~CompositorState() {
    // Stop the reader first so nothing else touches the fd while we drain, then
    // drain any lingering flip synchronously so KMS is not mid-page-flip on a
    // buffer we free, then idle the GPU before releasing Vulkan resources.
    StopFlipReader();
    if (flip_pending.load(std::memory_order_acquire)) {
      WaitForFlip(device.fd(), evctx);
    }
    if (composite_fence >= 0) {
      ::close(composite_fence);
      composite_fence = -1;
    }
    SetFlipFence(-1);
    if (vk_device != VK_NULL_HANDLE) {
      ihs::vulkan::QueueInterposer::DeviceWaitIdle(vk_device,
                                                   d().vkDeviceWaitIdle);
    }
    // Order matters: drop the scene (and the ring source's framebuffers) before
    // freeing the images/dma-bufs the framebuffers reference.
    scene.reset();
    ring_owner.reset();
    slots.clear();
    retired.clear();
    // The turn targets' framebuffers went with the ring above.
    turn_targets.clear();
    if (barrier_fence != VK_NULL_HANDLE) {
      d().vkDestroyFence(vk_device, barrier_fence, nullptr);
    }
    // Explicit-sync ring: fences + semaphores (the command buffers are freed
    // with the pool below). Device is idle here, so nothing is in flight.
    for (VkFence f : sync_fence) {
      if (f != VK_NULL_HANDLE) {
        d().vkDestroyFence(vk_device, f, nullptr);
      }
    }
    for (VkSemaphore s : sync_sem) {
      if (s != VK_NULL_HANDLE) {
        d().vkDestroySemaphore(vk_device, s, nullptr);
      }
    }
    // Imported producer acquire semaphores are otherwise only freed when their
    // ring slot comes round again, so the last kSyncRing frames' are still
    // held here.
    for (const auto& waits : acquire_waits) {
      for (VkSemaphore s : waits) {
        d().vkDestroySemaphore(vk_device, s, nullptr);
      }
    }
    for (VkSemaphore s : pending_acquire_waits) {
      d().vkDestroySemaphore(vk_device, s, nullptr);
    }
    for (const auto& frame_scratch : sample_scratch) {
      for (const SampleScratch& s : frame_scratch) {
        if (s.image != VK_NULL_HANDLE) {
          d().vkDestroyImage(vk_device, s.image, nullptr);
        }
        if (s.memory != VK_NULL_HANDLE) {
          d().vkFreeMemory(vk_device, s.memory, nullptr);
        }
      }
    }
    if (barrier_pool != VK_NULL_HANDLE) {
      d().vkDestroyCommandPool(vk_device, barrier_pool, nullptr);
    }
    if (have_master) {
      drmDropMaster(device.fd());
    }
  }

  drm::Device device;
  std::unique_ptr<drm::scene::LayerScene> scene;
  bool have_master = false;
  uint32_t fourcc = 0;
  // Render extent: the backing-store / Flutter-viewport size. For a 90/270
  // rotation this is the CRTC mode with width/height swapped (the GPU renders
  // landscape into a buffer the plane rotates onto a portrait panel).
  uint32_t width = 0;
  uint32_t height = 0;
  // Scanout extent: the CRTC mode (the plane's dst_rect). Equals width/height
  // when rotation is 0/180.
  uint32_t crtc_width = 0;
  uint32_t crtc_height = 0;
  // Plane rotation (DRM_MODE_ROTATE_*) applied to the scanned-out buffer.
  // ROTATE_0 when the GPU does the turn instead (see turn).
  uint64_t rotation = 0;
  // Set when --drm-rotation is turned on the GPU rather than by a plane
  // (#848): no plane on the CRTC offers the angle, the driver cannot rotate
  // any buffer layout the GPU can export, or IVI_DRMVK_GPU_ROTATION asks for
  // it. Each present then draws the finished frame turned into one of
  // turn_targets, which is what the scene scans out, unrotated. The engine's
  // slots never reach a plane, so they are allocated for rendering
  // (render_modifiers) rather than for scanout.
  std::optional<DisplayRotation> turn;
  // Panel-sized scanout buffers the turn draws into, ring slots 0..N-1. Three:
  // one scanning, one in the pending flip, one to draw.
  static constexpr size_t kTurnTargets = 3;
  std::vector<std::unique_ptr<drm_kms_vulkan::VulkanBackingStore>> turn_targets;
  int turn_scanning = -1;
  int turn_pending = -1;
  // The target this present draws into, chosen in PresentSlot. Raster thread.
  size_t turn_target = 0;
  // What the engine's slots allocate against when turned: anything the GPU
  // exports, so a sampleable layout can be had where the plane's set has none.
  std::vector<uint64_t> render_modifiers;
  // Whether the first committed frame's placement has been checked against
  // the rotation (RotationReachedPlane), and what it found. Raster thread only.
  bool rotation_checked = false;
  bool rotation_on_plane = false;
  // Modifiers the backing stores allocate against. For an unrotated scanout see
  // UnrotatedScanoutModifiers. For 90/270, see
  // RotatedScanoutModifiers: tiled where the driver has one it can rotate,
  // else LINEAR where the driver rotates that (amdgpu does not).
  std::vector<uint64_t> scanout_modifiers;
  // Set only when the display cannot import what the GPU exports, and the
  // buffers therefore come from a contiguous heap instead. Null means the
  // ordinary exported path; see the scanout probe in SetupCompositor.
  std::unique_ptr<drm_kms_vulkan::ContiguousAllocator> contiguous;
  // Per-stage present timings, when IVI_PROFILE / IVI_DRMVK_PROFILE is on.
  StageProfile stages;
  // Root-surface path only: the slot handed to the engine by get_next_image and
  // presented by present_image. -1 when that path is not in use.
  int root_slot = -1;

  // Ring of scanout buffers. The engine cycles through them
  // (avoid_backing_store_cache), rendering into a free slot while KMS scans
  // another; a single persistent layer presents whichever slot is ready.
  static constexpr size_t kMaxRing = 6;
  // Under Impeller the engine collects a store with the GPU still at work on
  // it; a slot is free for another frame only once the engine has called the
  // store's destruction callback (impeller_stores.h).
  ihs::vulkan::StoreDestructionGate store_gate;
  struct Slot {
    std::unique_ptr<drm_kms_vulkan::VulkanBackingStore> store;
    bool engine_owned = false;  // handed to the engine, not yet collected
    // Plane path only: this store's own framebuffer, as a scene source.
    // Built on first use and moved into the scene by add_layer, so a null
    // here means either "not on a plane" or "the scene owns it"; the layer
    // the scene keyed on store.get() is the authority.
    std::unique_ptr<VkBackingStoreLayerSource> scene_source;
  };
  std::vector<Slot> slots;
  std::unordered_map<const void*, size_t> key_to_slot;
  // Stores of an extent this output no longer has that the engine had not
  // collected when it changed: freed by their collect. Raster thread only.
  std::vector<std::unique_ptr<drm_kms_vulkan::VulkanBackingStore>> retired;
  // Single-layer path: the engine cycles slots and one persistent layer
  // presents whichever is ready. Unused when every layer gets its own plane.
  std::unique_ptr<VkScanoutRing>
      ring_owner;                 // until moved into the scene layer
  VkScanoutRing* ring = nullptr;  // stable; owned by the scene layer
  std::optional<drm::scene::LayerHandle> layer;
  // Plane path: identity tags the scene currently holds a layer for -- store
  // pointers for backing stores, pv_layer_tags entries for the layers of
  // platform views. drm-cxx retains layers across commits and exposes no
  // iteration beyond find_by_identity_tag, so the prune list lives here.
  std::vector<const void*> plane_layer_keys;
  PvLayerTags pv_layer_tags;
  // What this frame's platform-view layers look like on their planes (crop,
  // place, rotation, format), folded into the plan signature: those can move
  // while every FlutterLayer stays put.
  size_t pv_plan_sig = 0;
  // Buffers a platform view's pool displaced, held until the next flip
  // completes. drm-cxx fires on_release at displacement, not at flip, so
  // returning one straight away hands the producer a slot KMS is still
  // scanning out.
#if BUILD_COMPOSITOR
  // Platform-view surfaces only, and every consumer of these is already behind
  // the same guard -- this was the one declaration that was not.
  struct DeferredRelease {
    std::shared_ptr<ICompositorSurface> surface;
    std::uintptr_t key = 0;  // the ScanoutKey the pool cached the buffer under
    drm::sync::SyncFence fence;
  };
  std::mutex deferred_releases_mu;
  std::vector<DeferredRelease> deferred_releases;
#endif  // BUILD_COMPOSITOR
  // Platform-view frames on their way to the screen, reported through each
  // view's presentation sink when the flip that shows them completes.
  PresentationTracker presentation;
  // Serial of the latest commit handed to it, which the next flip event
  // reports. Raster thread writes, flip thread reads.
  std::atomic<uint64_t> presentation_serial{0};
  // A layer entered or left the scene, so the next commit must be a blocking
  // modeset: a plane appearing or leaving under NONBLOCK returns EBUSY.
  bool plane_topology_changed = false;
  // Signature of the layer set the last successful test() answered for, so an
  // unchanged frame commits without re-asking.
  size_t plane_plan_sig = 0;
  bool plane_plan_sig_valid = false;

  // Vsync pacing. The first commit is a blocking modeset; subsequent commits
  // are non-blocking page flips whose completion the async reader drains.
  bool first_commit = true;
  // The next first commit is the one after a session resume.
  bool resumed = false;
  // When that commit was done, until the next flip event; 0 otherwise. An event
  // from before it belongs to a flip made before the pause (OnFlipEvent).
  std::atomic<uint64_t> resumed_ns{0};
  // Call after a blocking modeset.
  void NoteModeset() {
    first_commit = false;
    if (std::exchange(resumed, false)) {
      resumed_ns.store(MonotonicNs(), std::memory_order_release);
    }
  }
  // Set on the raster thread when a non-blocking flip is queued, cleared on the
  // reader thread when its event arrives — hence atomic. scanning_slot /
  // pending_slot stay raster-thread-local (present_layers only).
  std::atomic<bool> flip_pending{false};
  // Signals when the GPU has drawn the frame of the flip committed last; -1
  // for one that was waited for before the commit. Set on the raster thread,
  // read by the stall detector too.
  mutable std::mutex flip_fence_mu;
  int flip_fence = -1;
  // Keep a copy of @p fd in place of the last one; -1 for none.
  void SetFlipFence(const int fd) {
    const std::lock_guard<std::mutex> lock(flip_fence_mu);
    if (flip_fence >= 0) {
      ::close(flip_fence);
    }
    flip_fence = fd >= 0 ? ::fcntl(fd, F_DUPFD_CLOEXEC, 0) : -1;
  }
  // What a wait for the flip that has run out of @p timeout may still take.
  std::chrono::nanoseconds FlipGrace(
      const std::chrono::nanoseconds timeout) const {
    const std::lock_guard<std::mutex> lock(flip_fence_mu);
    return FlipGraceLeft(flip_fence, MonotonicNs(), timeout);
  }
  // Whether the frame committed last was committed with a fence.
  bool FlipFenced() const {
    const std::lock_guard<std::mutex> lock(flip_fence_mu);
    return flip_fence >= 0;
  }
  // Whether the GPU still draws the frame committed last.
  bool StillDrawing() const {
    const std::lock_guard<std::mutex> lock(flip_fence_mu);
    if (flip_fence < 0) {
      return false;
    }
    pollfd pfd{flip_fence, POLLIN, 0};
    return ::poll(&pfd, 1, 0) == 0;
  }
  // When the GPU was done with the frame committed last: 0 while it is not,
  // @p otherwise for one that was waited for before the commit.
  uint64_t DrawnNs(const uint64_t otherwise) const {
    const std::lock_guard<std::mutex> lock(flip_fence_mu);
    return flip_fence < 0 ? otherwise : SyncFileSignaledNs(flip_fence);
  }
  // Where Flutter started to draw a frame and handed it over, and whether the
  // one ahead still waited to be shown then. Raster thread only.
  struct DrawTime {
    uint64_t start_ns{0};
    uint64_t end_ns{0};
    bool behind{false};
  };
  uint64_t draw_start_ns{0};
  DrawTime committed{};
  LateFrameCatchUp catch_up;
  std::atomic<uint64_t> caught_up{0};
  // The frame Flutter hands over now.
  DrawTime TakeDrawTime() {
    return {std::exchange(draw_start_ns, 0), MonotonicNs(),
            flip_pending.load(std::memory_order_acquire)};
  }
  // Call with flip_pending cleared.
  void WakeFlipWaiters() const {
    // Taken so that a waiter is either before its check or asleep.
    {
      const std::lock_guard<std::mutex> lock(flip_wake_mu);
    }
    flip_wake_cv.notify_all();
  }
  mutable std::mutex flip_wake_mu;
  mutable std::condition_variable flip_wake_cv;
  // Wait for the flip in flight, and say how many ms that took. Bounded,
  // with separate outcomes for a lost event and a GPU stall. Proceeding
  // during a stall could hand out a buffer that is still on screen.
  uint32_t AwaitFlip() const {
    constexpr std::chrono::milliseconds kTimeout{100};
    const auto start = std::chrono::steady_clock::now();
    const FlipWaitBudget budget(start);
    auto deadline = start + kTimeout;
    while (flip_pending.load(std::memory_order_acquire)) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        const auto left = FlipGrace(kTimeout);
        const auto result = budget.Extend(now, left, deadline);
        if (result == FlipWaitBudget::Result::kGraceExpired) {
          break;
        }
        if (result == FlipWaitBudget::Result::kStalled) {
          if (!flip_pending.load(std::memory_order_acquire)) {
            break;
          }
          shutdown_guard::ExitOnFlipStall();
        }
      }
      // Woken by the flip. The slice bounds the wait where the flag is cleared
      // without a wake, as a pause does.
      std::unique_lock<std::mutex> lock(flip_wake_mu);
      flip_wake_cv.wait_until(
          lock, std::min(deadline, now + std::chrono::milliseconds(5)),
          [this] { return !flip_pending.load(std::memory_order_acquire); });
    }
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start)
            .count());
  }
  int scanning_slot = -1;  // slot the CRTC is currently scanning
  int pending_slot = -1;   // slot in the in-flight non-blocking flip
  // Plane path: the same two facts, but per plane. One plane scans one slot,
  // so the ints above suffice for the blend path; with a plane per layer
  // several slots are live at once and recycling any of them tears the frame
  // KMS is still reading.
  std::vector<size_t> plane_scanning_slots;
  std::vector<size_t> plane_pending_slots;
  // Connector refresh period: from setup, then any refresh-only change. Read
  // by the flip reader as well as the raster thread.
  std::atomic<uint32_t> period_ns{16'666'667U};
  // The last flip's vblank timestamp (reader thread writes, raster reads), and
  // how far before the next vblank a present composites and commits (0 = at
  // once). See repaint_window.h.
  std::atomic<uint64_t> last_flip_ns{0};
  std::atomic<uint64_t> repaint_window_ns{0};
  // The window's floor (from setup) and whether it adapts; and the vblank the
  // commit in flight is meant for (raster writes, reader reads; 0 = none), so
  // its flip can tell whether it missed.
  std::atomic<uint64_t> repaint_window_base_ns{0};
  bool repaint_window_adapts = true;
  std::atomic<uint64_t> commit_target_ns{0};
  // How long the blend path's composite takes on the GPU (TrackCompositeNs),
  // which the window has to leave room for; and, on the explicit-sync path,
  // the last composite's sync_file and when it was submitted, read by the next
  // present once its flip has landed. Raster thread only.
  uint64_t composite_ns = 0;
  int composite_fence = -1;
  uint64_t composite_submit_ns = 0;
  // How long the window held the last present (0 = not held). Raster thread
  // only; for tests.
  uint64_t last_hold_ns = 0;
  // The window presents wait for now: repaint_window_ns, widened to fit the
  // composite (EffectiveRepaintWindowNs). Published as the latch lead.
  std::atomic<uint64_t> effective_window_ns{0};
  // What PlatformViewLatchLeadNs reports, kept here so another thread never
  // reads the raster thread's plane-path flags.
  std::atomic<uint32_t> pv_latch_lead_ns{0};
  drmEventContext evctx{};

  // Async page-flip reader: an asio descriptor over the DRM fd on its own
  // io_context thread. async_wait -> drmHandleEvent(evctx) -> OnFlipEvent,
  // which returns the vsync baton. Replaces the synchronous WaitForFlip poll so
  // the raster thread never blocks and Flutter paces to the real refresh.
  std::unique_ptr<asio::io_context> flip_ioc;
  std::optional<asio::executor_work_guard<asio::io_context::executor_type>>
      flip_work;
  std::optional<asio::posix::stream_descriptor> flip_fd;
  std::thread flip_thread;
  bool flip_reader_running = false;

  // Scanout hand-off: drives each backing-store image's layout/cache between
  // the renderer and the KMS scanout engine.
  VkDevice vk_device = VK_NULL_HANDLE;
  VkCommandPool barrier_pool = VK_NULL_HANDLE;
  VkFence barrier_fence = VK_NULL_HANDLE;  // CPU-wait fallback path

  // Explicit-sync ring: the scanout barrier signals sync_sem[i], exported as a
  // sync_file the scene wires to the plane IN_FENCE_FD (KMS waits on the GPU;
  // the raster thread never blocks). N deep so re-recording cmd[i] only waits
  // on the N-frames-old fence, which is already retired — no per-frame stall.
  static constexpr size_t kSyncRing = 3;
  std::array<VkCommandBuffer, kSyncRing> sync_cmd{};
  std::array<VkFence, kSyncRing> sync_fence{};
  std::array<VkSemaphore, kSyncRing> sync_sem{};
  // Producer acquire fences imported for the frame recorded into each ring
  // slot. Destroyed when that slot comes round again, which is after its fence
  // has been waited -- so the submit that waited on them has retired.
  std::array<std::vector<VkSemaphore>, kSyncRing> acquire_waits{};
  // Collected while recording the current frame, moved into the slot at submit.
  std::vector<VkSemaphore> pending_acquire_waits{};

  // Sampleable copies of backing stores the GPU refuses to sample directly
  // (#617). Ringed on the same index as sync_cmd/sync_fence, so the submit
  // that last read scratch[i] is exactly the one waited on before entry i is
  // re-recorded -- which is why the copy needs no synchronization of its own.
  // A vector per frame because one frame can composite several such stores.
  struct SampleScratch {
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    uint32_t width{0};
    uint32_t height{0};
    VkFormat format{VK_FORMAT_UNDEFINED};
  };
  std::array<std::vector<SampleScratch>, kSyncRing> sample_scratch{};
  bool explicit_sync = false;

  uint64_t frame = 0;
};

bool VulkanDrmBackend::SetupCompositor(std::string& err) {
  drm_kms_vulkan::ScanoutTarget target;
  // Give every layer its own KMS plane rather than blending them into one.
  // Off by default while it proves out; the blend path stays the fallback and
  // is what runs whenever a frame's layers do not all get planes.
  // On every output: the outputs of a card share a PlaneClaims, so no two
  // scenes put a layer on the same shared overlay plane (#1005).
  plane_layers_ = std::getenv("IVI_DRMVK_PLANE_LAYERS") != nullptr;
  // An overlay layer needs an alpha channel or it paints opaque black over
  // whatever plane is below it -- Flutter draws transparent pixels where a
  // platform view shows through. The blend path does not care, because it
  // composites into one opaque target, so only ask for alpha when the planes
  // are in play and the choice can still cost a modifier.
  const uint32_t scanout_fourcc =
      plane_layers_ ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888;
  // Probe through the lease fd when we have one. Not an optimization: the
  // kernel scopes that fd's view to the leased objects, so this finds exactly
  // the connector we hold, where re-opening the card by path would enumerate
  // the whole card and could pick one the compositor is still driving -- and
  // may not be permitted at all.
  // And on the session's own fd, where there is one: the kernel looks for a
  // display only for the master. Any other fd reads what the last look found,
  // which is nothing where no console or compositor ran before.
  const int probe_fd = injected_fd_ >= 0            ? injected_fd_
                       : reopened_card_.has_value() ? reopened_card_->fd()
                       : shared_device_ != nullptr  ? shared_device_->fd()
                                                    : -1;
  const bool discovered =
      probe_fd >= 0
          ? drm_kms_vulkan::DiscoverScanoutTarget(
                probe_fd, scanout_fourcc, mode_spec_, lease_connector_id_,
                target, err, connector_name_, taken_crtcs_)
          : drm_kms_vulkan::DiscoverScanoutTarget(drm_device_, scanout_fourcc,
                                                  mode_spec_, connector_name_,
                                                  target, err, taken_crtcs_);
  if (!discovered) {
    return false;
  }
  // A plane that advertises no IN_FORMATS is not saying "nothing works", it is
  // saying nothing at all: the property is optional and a modifier-blind KMS
  // driver omits it. The legal reading is the implicit modifier, which is
  // linear. Measured on a split render/display SoC where 0 of 14 planes carry
  // IN_FORMATS: gbm allocates LINEAR, drmModeAddFB2WithModifiers accepts a
  // LINEAR framebuffer, and drm-kms-egl scans out on that path at full rate --
  // so refusing here rejected a configuration the same card runs happily.
  //
  // Negotiate against LINEAR rather than against the empty set, so the ICD is
  // still asked whether it can export it. If it cannot, the result is empty
  // and the refusal below stands, which is the honest answer.
  const bool plane_modifiers_unknown = target.plane_modifiers.empty();
  const std::vector<uint64_t> implicit_linear{DRM_FORMAT_MOD_LINEAR};
  // Without the modifier extension the GPU cannot be asked, and what it can
  // scan out is a linear image from a contiguous heap: LINEAR, if the plane
  // takes it.
  const bool plane_takes_linear =
      plane_modifiers_unknown ||
      std::find(target.plane_modifiers.begin(), target.plane_modifiers.end(),
                DRM_FORMAT_MOD_LINEAR) != target.plane_modifiers.end();
  const std::vector<uint64_t> allowed =
      has_drm_modifiers_
          ? drm_kms_vulkan::NegotiateModifiers(
                physical_device_, VK_FORMAT_B8G8R8A8_UNORM,
                plane_modifiers_unknown ? implicit_linear
                                        : target.plane_modifiers)
          : (plane_takes_linear ? implicit_linear : std::vector<uint64_t>{});
  if (allowed.empty()) {
    err = plane_modifiers_unknown
              ? "scanout plane advertises no IN_FORMATS and the GPU cannot "
                "export a linear image for this format"
              : "no modifier common to the GPU and the scanout plane";
    return false;
  }
  if (plane_modifiers_unknown) {
    ihs::log::info(
        "[VulkanDrmBackend] scanout plane advertises no IN_FORMATS; using the "
        "implicit (linear) modifier");
  }
  ihs::log::info(
      "[VulkanDrmBackend] scanout target: connector {} crtc {} plane {} mode "
      "{}x{}; {} modifier(s) negotiated",
      target.connector_id, target.crtc_id, target.primary_plane_id,
      target.mode_width, target.mode_height, allowed.size());
  {
    std::string adv;
    for (auto m : target.plane_modifiers) {
      adv += " " + drm_kms_vulkan::DescribeModifier(m);
    }
    std::string neg;
    for (auto m : allowed) {
      neg += " " + drm_kms_vulkan::DescribeModifier(m);
    }
    ihs::log::info("[VulkanDrmBackend] plane modifiers advertised:{}", adv);
    ihs::log::info("[VulkanDrmBackend] modifiers negotiated:{}", neg);
  }

  // On a lease, adopt the fd rather than opening the card: it is already master
  // over its leased object set, its view is correctly scoped, and a leased
  // client may not be permitted to open the node at all. from_fd borrows -- the
  // fd stays owned by fd_owner_ (the LeaseHold), so CompositorState's Device
  // will not close it.
  std::optional<drm::Device> dev;
  if (injected_fd_ >= 0) {
    dev.emplace(drm::Device::from_fd(injected_fd_));
  } else if (reopened_card_.has_value()) {
    dev = std::move(reopened_card_);
    reopened_card_.reset();
    owns_card_fd_ = primary_->CardOwner(drm_device_) == nullptr;
  } else if (primary_ != nullptr && other_card_) {
    // Another card: through the session when there is one, so it is paused
    // and resumed with the rest, else opened here, taking master below. A
    // second output on the same card shares this one's fd.
    VulkanDrmBackend* sibling = nullptr;
    for (const auto& o : primary_->extra_outputs_) {
      if (o->other_card_ && o->compositor_ &&
          homescreen::DrmSession::SameDevice(o->drm_device_, drm_device_)) {
        sibling = o.get();
        break;
      }
    }
    if (sibling != nullptr) {
      dev.emplace(drm::Device::from_fd(sibling->compositor_->device.fd()));
    } else if (primary_->session_ != nullptr) {
      const int fd = primary_->session_->TakeDevice(drm_device_);
      if (fd < 0) {
        err = "the session would not give " + drm_device_;
        return false;
      }
      dev.emplace(drm::Device::from_fd(fd));
      owns_card_fd_ = true;
    } else {
      auto dev_exp = drm::Device::open(drm_device_);
      if (!dev_exp) {
        err = "drm::Device::open: " + dev_exp.error().message();
        return false;
      }
      dev.emplace(std::move(dev_exp.value()));
      own_card_master_ = true;
      owns_card_fd_ = true;
    }
  } else if (primary_ != nullptr) {
    // An additional output commits on the primary's fd, so the primary's flip
    // reader sees its events and the session's master covers it.
    dev.emplace(drm::Device::from_fd(primary_->compositor_->device.fd()));
  } else if (shared_device_ != nullptr) {
    // The DrmDisplay already opened this card -- through libseat when there is
    // a seat. Adopt that fd rather than opening the node again: only a device
    // the seat tracks gets a resume callback on VT switch-in, and a second fd
    // of our own is not one. from_fd borrows; the DrmDisplay owns it.
    dev.emplace(drm::Device::from_fd(shared_device_->fd()));
  } else {
    // No display to take one from (a unit fixture): open the node ourselves,
    // which is the --drm-no-seat arrangement and takes master below.
    auto dev_exp = drm::Device::open(drm_device_);
    if (!dev_exp) {
      err = "drm::Device::open: " + dev_exp.error().message();
      return false;
    }
    dev.emplace(std::move(dev_exp.value()));
  }
  auto state = std::make_unique<CompositorState>(std::move(*dev));
  (void)state->device.enable_atomic();
  (void)state->device.enable_universal_planes();
  state->fourcc = scanout_fourcc;
  // The CRTC always scans its native mode; a 90/270 rotation swaps the render
  // extent (backing stores + Flutter viewport) so the GPU paints landscape into
  // a buffer the plane rotates onto the portrait panel. 0/180 keep the extents
  // equal.
  state->crtc_width = target.mode_width;
  state->crtc_height = target.mode_height;
  const bool swap = (rotation_ == 90 || rotation_ == 270);
  state->width = swap ? target.mode_height : target.mode_width;
  state->height = swap ? target.mode_width : target.mode_height;
  state->rotation = drm_kms_vulkan::RotationToDrmFlag(rotation_);

  // The KMS driver, not the Vulkan one: whether a LINEAR buffer can be scanned
  // out rotated is the display's question.
  std::string kms_driver;
  if (drmVersionPtr v = drmGetVersion(state->device.fd()); v != nullptr) {
    if (v->name != nullptr) {
      kms_driver = v->name;
    }
    drmFreeVersion(v);
  }

  drm::scene::LayerScene::Config scfg{};
  scfg.crtc_id = target.crtc_id;
  scfg.connector_id = target.connector_id;
  scfg.mode = target.mode;
  auto scene_exp = drm::scene::LayerScene::create(state->device, scfg);
  if (!scene_exp) {
    err = "LayerScene::create: " + scene_exp.error().message();
    return false;
  }
  state->scene = std::move(scene_exp.value());

  // Who turns the picture. A plane does when one on this CRTC that scans out
  // the format offers the angle (asked before the first commit, #838) and,
  // for 90/270, the driver can rotate a buffer layout the GPU exports: a tiled
  // one where there is one, else LINEAR where the driver rotates that (amdgpu
  // does not, and never DCC). Otherwise the GPU turns each frame into a
  // panel-sized buffer the plane scans out unrotated (#848), rather than the
  // layer being composited unrotated or the angle refused. What passes here is
  // put to the kernel below, once this backend may commit.
  std::string turn_reason;
  if (rotation_ != 0) {
    const uint64_t bits = state->scene->candidate_rotation(state->fourcc);
    if (std::getenv("IVI_DRMVK_GPU_ROTATION") != nullptr) {
      turn_reason = "IVI_DRMVK_GPU_ROTATION is set";
    } else if (!drm_kms_vulkan::RotationSupported(bits, state->rotation)) {
      turn_reason = fmt::format(
          "no plane that scans out this format offers it (they offer: {})",
          drm_kms_vulkan::DescribeRotationBits(bits));
    } else if (swap) {
      state->scanout_modifiers =
          drm_kms_vulkan::RotatedScanoutModifiers(allowed, kms_driver);
      if (state->scanout_modifiers.empty()) {
        turn_reason = fmt::format(
            "{} cannot rotate any negotiated scanout modifier (no tiled "
            "non-DCC one, and it does not rotate LINEAR)",
            kms_driver);
      }
    }
  }
  // Turn on the GPU from here on: the plane scans out the panel unrotated.
  // Returns false, with err set, when the GPU cannot: turned slots are
  // allocated against DRM format modifiers.
  const auto turn_on_gpu = [&](const std::string& why) {
#if BUILD_COMPOSITOR
    if (!has_drm_modifiers_) {
      err = fmt::format(
          "--drm-rotation {} must be turned on the GPU ({}), which needs "
          "VK_EXT_image_drm_format_modifier; this GPU has none",
          rotation_, why);
      return false;
    }
    state->turn = DisplayRotation{rotation_, static_cast<int32_t>(state->width),
                                  static_cast<int32_t>(state->height),
                                  static_cast<int32_t>(state->crtc_width),
                                  static_cast<int32_t>(state->crtc_height)};
    state->rotation = DRM_MODE_ROTATE_0;
    state->scanout_modifiers =
        UnrotatedScanoutModifiers(allowed, caps_.driver_id);
    state->render_modifiers = drm_kms_vulkan::ExportableModifiers(
        physical_device_, VK_FORMAT_B8G8R8A8_UNORM);
    if (state->render_modifiers.empty()) {
      state->render_modifiers = allowed;
    }
    ihs::log::info(
        "[VulkanDrmBackend] rotation {} turned on the GPU: {}. Each frame is "
        "drawn turned into a {}x{} scanout buffer",
        rotation_, why, state->crtc_width, state->crtc_height);
    // A plane per layer would put each store on the panel unturned.
    if (plane_layers_) {
      plane_layers_ = false;
      ihs::log::info(
          "[VulkanDrmBackend] IVI_DRMVK_PLANE_LAYERS ignored: the GPU turns "
          "every frame into one buffer");
    }
    return true;
#else
    // The turn is drawn by the layer compositor, which only this build has.
    err = fmt::format(
        "--drm-rotation {} cannot be served on crtc {}: {}, and turning it on "
        "the GPU needs a build with BUILD_COMPOSITOR",
        rotation_, target.crtc_id, why);
    return false;
#endif
  };
  if (!turn_reason.empty()) {
    if (!turn_on_gpu(turn_reason)) {
      return false;
    }
  } else if (swap) {
    std::string picked;
    for (const auto m : state->scanout_modifiers) {
      picked += " " + drm_kms_vulkan::DescribeModifier(m);
    }
    ihs::log::info("[VulkanDrmBackend] rotation {} backing-store modifiers:{}",
                   rotation_, picked);
  } else {
    state->scanout_modifiers =
        UnrotatedScanoutModifiers(allowed, caps_.driver_id);
  }

  if (plane_layers_) {
    // Bias every overlay's zpos by the primary's own. A raw zpos of 1 sits
    // below a primary whose zpos is 2 (amdgpu does this) and inverts the
    // stack; zpos_min is the right read, being the only legal value when the
    // property is immutable and the lowest slot when it is not.
    if (auto reg = drm::planes::PlaneRegistry::enumerate(state->device)) {
      for (const auto& p : reg->all()) {
        if (p.id == target.primary_plane_id) {
          primary_zpos_ = static_cast<int>(p.zpos_min.value_or(0));
          break;
        }
      }
      // The registry indexes planes by the CRTC's position in the card's
      // resource list, not its id.
      if (drmModeRes* res = drmModeGetResources(state->device.fd());
          res != nullptr) {
        for (int i = 0; i < res->count_crtcs; ++i) {
          if (res->crtcs[i] == target.crtc_id) {
            plane_formats_ = PlaneFormats(*reg, static_cast<uint32_t>(i),
                                          state->device.fd());
            scanout_memory_ = ScanoutMemory(state->device.fd());
            break;
          }
        }
        drmModeFreeResources(res);
      }
    }
    crtc_plane_count_ = target.plane_count;
    ihs::log::info(
        "[VulkanDrmBackend] plane layers enabled (IVI_DRMVK_PLANE_LAYERS); "
        "primary zpos {}, {} planes, backing stores ARGB8888",
        primary_zpos_, crtc_plane_count_);
  }

  // Probe the scanout path once: allocate a mode-sized backing store and try to
  // import it as a KMS framebuffer. This is also what chooses between the two
  // allocation directions, and it lets the hardware answer rather than a driver
  // allowlist: a display whose scanout engine has no IOMMU cannot address the
  // render GPU's scattered export, and says so here by failing the import. The
  // fallback below allocates contiguously instead and has both sides import
  // that. Doing it once at setup keeps a per-frame CreateBackingStore from
  // discovering the same thing against a live display. The probe image and its
  // framebuffer are released immediately (ring before store, so the framebuffer
  // is gone before the memory it references), or, when a plane is to rotate,
  // once the kernel has been asked about it.
  std::unique_ptr<drm_kms_vulkan::VulkanBackingStore> rotated_store;
  std::unique_ptr<VkScanoutRing> rotated_ring;
  {
    std::string probe_err;
    // Turned, what scans out is the panel-sized turn target, not the slots.
    const uint32_t probe_w = state->turn ? state->crtc_width : state->width;
    const uint32_t probe_h = state->turn ? state->crtc_height : state->height;
    // Without modifiers the GPU cannot export a scanout buffer at all, so go
    // straight to the contiguous heap. The same where the display's answer to
    // the probe means nothing.
    const bool needs_contiguous =
        NeedsContiguousScanout(kms_driver, DisplayHasIommu(state->device.fd()));
    std::unique_ptr<drm_kms_vulkan::VulkanBackingStore> probe;
    auto probe_ring = std::make_unique<VkScanoutRing>();
    bool exported_scans_out = false;
    if (has_drm_modifiers_ && !needs_contiguous) {
      probe = drm_kms_vulkan::VulkanBackingStore::Create(
          physical_device_, device_, probe_w, probe_h, VK_FORMAT_B8G8R8A8_UNORM,
          state->fourcc, state->scanout_modifiers, probe_err);
      if (!probe) {
        err = "scanout buffer allocation failed: " + probe_err;
        return false;
      }
      exported_scans_out = probe_ring
                               ->AddSlot(state->device, *probe, state->fourcc,
                                         /*expected_to_fail=*/true)
                               .has_value();
    }
    if (!exported_scans_out) {
      // The display cannot address what the GPU exported. Turn the buffer
      // around: allocate it from a contiguous heap instead, and have both the
      // display and the GPU import that. Probed the same way, so the fallback
      // is only adopted once it has actually scanned in.
      probe.reset();
      std::string alloc_err;
      auto contiguous = drm_kms_vulkan::ContiguousAllocator::Open(alloc_err);
      if (!contiguous) {
        // Without modifiers nothing was exported: the heap is the only way,
        // and the usual cause is access to it, which the board can grant.
        err = has_drm_modifiers_
                  ? "the display cannot import the GPU's exported buffers and "
                    "no contiguous dma-heap is available to allocate from "
                    "instead (" +
                        alloc_err +
                        "); use the GL backend (drm_kms_egl) on this hardware"
                  : "the GPU has no DRM format modifiers, so scanout needs a "
                    "contiguous dma-heap, and none could be opened (" +
                        alloc_err +
                        "); see \"Board setup\" in the drm_kms_vulkan README";
        return false;
      }
      std::string imported_err;
      probe = drm_kms_vulkan::VulkanBackingStore::CreateImported(
          physical_device_, device_, probe_w, probe_h, VK_FORMAT_B8G8R8A8_UNORM,
          state->fourcc, *contiguous, imported_err, has_drm_modifiers_);
      if (!probe) {
        err =
            "the display cannot import the GPU's exported buffers, and the "
            "contiguous fallback failed to allocate: " +
            imported_err;
        return false;
      }
      if (!probe_ring->AddSlot(state->device, *probe, state->fourcc)) {
        err =
            "neither the GPU's exported buffers nor a contiguous heap "
            "allocation can be scanned out on this display — use the GL "
            "backend (drm_kms_egl) on this hardware";
        return false;
      }
      if (needs_contiguous) {
        ihs::log::info(
            "[VulkanDrmBackend] the {} display has no IOMMU; scanning out of "
            "the '{}' contiguous heap",
            kms_driver, contiguous->name());
      } else if (has_drm_modifiers_) {
        ihs::log::info(
            "[VulkanDrmBackend] the display cannot import the GPU's exported "
            "buffers; scanning out of the '{}' contiguous heap instead",
            contiguous->name());
      } else {
        ihs::log::info(
            "[VulkanDrmBackend] the GPU has no DRM format modifiers; scanning "
            "out linear images from the '{}' contiguous heap",
            contiguous->name());
      }
      // Linear is the only layout a contiguous heap allocation has, so a plane
      // can do a 90/270 rotation this way only where the driver rotates
      // LINEAR. 0/180 never needed more. Where it cannot, the GPU turns it.
      if (swap && !state->turn && !drm_kms_vulkan::LinearRotates(kms_driver)) {
        if (!turn_on_gpu(fmt::format(
                "the contiguous heap this display needs allocates LINEAR only, "
                "which {} does not rotate",
                kms_driver))) {
          return false;
        }
      }
      state->scanout_modifiers.assign(1, DRM_FORMAT_MOD_LINEAR);
      state->contiguous = std::move(contiguous);
    }
    if (rotation_ != 0 && !state->turn) {
      rotated_store = std::move(probe);
      rotated_ring = std::move(probe_ring);
    }
  }

  // Command pool + fence for the per-frame scanout hand-off barriers.
  state->vk_device = device_;
  VkCommandPoolCreateInfo pci{};
  pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = graphics_queue_family_;
  if (d().vkCreateCommandPool(device_, &pci, nullptr, &state->barrier_pool) !=
      VK_SUCCESS) {
    err = "vkCreateCommandPool for scanout hand-off failed";
    return false;
  }
  VkFenceCreateInfo fci{};
  fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  if (d().vkCreateFence(device_, &fci, nullptr, &state->barrier_fence) !=
      VK_SUCCESS) {
    err = "vkCreateFence for scanout hand-off failed";
    return false;
  }

  // Explicit-sync ring (VK_KHR_external_semaphore_fd). Build a small ring of
  // (command buffer, signaled fence, SYNC_FD-exportable semaphore) so the
  // scanout barrier signals a fence the kernel waits on via IN_FENCE_FD rather
  // than the raster thread CPU-blocking. If the device can't export a SYNC_FD
  // semaphore, explicit_sync stays false and the CPU-fence path (barrier_fence)
  // runs — same output, one raster-thread stall per frame.
  // --drm-explicit-sync / [view] drm_explicit_sync. kNo takes the CPU-fence
  // path outright; kYes is a demand, and is answered below rather than here so
  // a device that cannot export a SYNC_FD semaphore fails loudly instead of
  // quietly running the fallback the operator just ruled out. The env var stays
  // as the older spelling of kNo.
  const bool sync_forced_off =
      explicit_sync_pref_ == drm_config::TriState::kNo ||
      std::getenv("IVI_DRMVK_NO_EXPLICIT_SYNC") != nullptr;
  // The VeriSilicon driver's exported SYNC_FD signals before the GPU's
  // writes reach the scanout buffer: KMS flips onto a frame still being
  // drawn, and whatever changed since the last frame flickers. Its own
  // VkFence is reliable, so take the CPU-fence path there unless explicit
  // sync was asked for by name.
  const bool sync_unreliable =
      caps_.vendor_id == kVendorIdVsi &&
      explicit_sync_pref_ != drm_config::TriState::kYes;
  if (d().vkGetSemaphoreFdKHR != nullptr && !sync_forced_off &&
      !sync_unreliable) {
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = state->barrier_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = CompositorState::kSyncRing;
    bool ok = d().vkAllocateCommandBuffers(
                  device_, &cbai, state->sync_cmd.data()) == VK_SUCCESS;
    for (size_t i = 0; ok && i < CompositorState::kSyncRing; ++i) {
      // Signaled so the first kSyncRing re-record waits pass immediately.
      VkFenceCreateInfo sfci{};
      sfci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
      sfci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
      ok = d().vkCreateFence(device_, &sfci, nullptr, &state->sync_fence[i]) ==
           VK_SUCCESS;
      if (!ok) {
        break;
      }
      VkExportSemaphoreCreateInfo esci{};
      esci.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
      esci.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
      VkSemaphoreCreateInfo sci{};
      sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
      sci.pNext = &esci;
      ok = d().vkCreateSemaphore(device_, &sci, nullptr, &state->sync_sem[i]) ==
           VK_SUCCESS;
    }
    state->explicit_sync = ok;
  }
  // An explicit demand that the device cannot meet is an error, not a silent
  // downgrade: the operator asked for KMS-side waits, and the CPU-fence path
  // stalls the raster thread every frame instead. Saying so beats leaving them
  // to infer it from a log line they did not know to read.
  if (!state->explicit_sync &&
      explicit_sync_pref_ == drm_config::TriState::kYes) {
    err =
        "--drm-explicit-sync=yes but the device cannot export a SYNC_FD "
        "semaphore (VK_KHR_external_semaphore_fd); pass auto to fall back to "
        "the CPU-fence path";
    return false;
  }
  ihs::log::info("[VulkanDrmBackend] scanout sync: {}{}",
                 state->explicit_sync ? "explicit (IN_FENCE_FD)" : "CPU fence",
                 sync_forced_off ? " (forced off by configuration)"
                 : sync_unreliable
                     ? " (this driver's exported fences signal early)"
                     : "");

  // Page-flip event routing: the commit passes `this` as user_data (see
  // present), so the handler recovers the backend and returns the vsync baton
  // with the kernel scanout time.
  state->evctx.version = 2;
  state->evctx.page_flip_handler = [](int /*fd*/, unsigned int sequence,
                                      unsigned int tv_sec, unsigned int tv_usec,
                                      void* user_data) {
    static_cast<VulkanDrmBackend*>(user_data)->OnFlipEvent(sequence, tv_sec,
                                                           tv_usec);
  };

  // Master is libseat's to hand over for a device taken through the seat, and
  // the lessor's on a lease. Taking it ourselves there is both unnecessary and
  // the thing that made VK_KHR_display's loader grab fail with EPERM.
  const bool own_master =
      own_card_master_ ||
      (injected_fd_ < 0 && shared_device_ == nullptr && primary_ == nullptr);
  if (own_master && drmSetMaster(state->device.fd()) != 0) {
    if (const int set_err = errno;
        set_err == EBUSY || set_err == EACCES || set_err == EPERM) {
      // Read-only enumeration (DrmOutputProvider / ResolveDrmDevice) succeeds
      // without master, so a card can resolve here yet refuse master because
      // another DRM master already holds it.
      err = std::string("cannot acquire DRM master (") +
            std::strerror(set_err) +
            "): another display server (gdm / gnome-shell / sddm / Xorg / a "
            "Wayland compositor) already holds this card. Stop it or run from "
            "a bare TTY.";
    } else {
      err = std::string("drmSetMaster: ") + std::strerror(set_err);
    }
    return false;
  }
  state->have_master = own_master;

  if (rotated_ring != nullptr) {
    const std::string refusal =
        RotationRefusal(state->device, scfg, std::move(rotated_ring),
                        state->crtc_width, state->crtc_height, state->rotation,
                        plane_claims_ ? plane_claims_->HeldByOthers(this)
                                      : std::vector<uint32_t>{});
    rotated_store.reset();
    if (!refusal.empty()) {
      if (!turn_on_gpu(refusal)) {
        return false;
      }
      if (state->contiguous) {
        state->scanout_modifiers.assign(1, DRM_FORMAT_MOD_LINEAR);
      }
    }
  }
  if (state->turn && !CreateTurnTargets(*state, err)) {
    return false;
  }

  width_ = state->width;
  height_ = state->height;
  compositor_ = std::move(state);
  // Say which arrangement this is, not just that it worked: "master acquired"
  // on a device we adopted would be a lie, and the difference decides whether a
  // VT switch can ever resume this backend. "the display" rather than "the
  // seat": DrmDisplay owns the fd either way, and it takes master itself under
  // --drm-no-seat, where naming a seat would be wrong twice over.
  ihs::log::info(
      "[VulkanDrmBackend] compositor ready: {}x{}, master {}", width_, height_,
      own_master
          ? "acquired (own fd)"
          : (injected_fd_ >= 0 ? "held by the lease" : "held by the display"));

  // Refresh-adaptive pacing: tell the vsync provider the connector's period so
  // Flutter targets the real refresh, and start the async page-flip reader that
  // returns each frame's baton on vblank.
  // From the timings: vrefresh is DIV_ROUND_CLOSEST of the real rate, so a
  // 59.94Hz mode would report 60 and give a budget 16.6us short (#762). One
  // computation feeding both the reported rate and the pacing period, so the
  // two cannot disagree -- the invariant #758 built.
  const uint32_t timing_ns = ModeRefreshPeriodNs(
      target.mode.clock, target.mode.htotal, target.mode.vtotal);
  mode_period_ns_.store(timing_ns, std::memory_order_release);
  // Kept so a later reconfigure has something to compare against (#765).
  {
    const std::lock_guard<std::mutex> lock(mode_mu_);
    scanout_mode_ = target.mode;
  }
  scanout_fourcc_ = scanout_fourcc;
  scanout_connector_id_ = target.connector_id;
  scanout_connector_name_ = target.connector_name;
  scanout_width_mm_ = target.width_mm;
  scanout_height_mm_ = target.height_mm;
  scanout_crtc_id_ = target.crtc_id;
  const uint32_t period_ns = timing_ns > 0 ? timing_ns : 16'666'667U;
  compositor_->period_ns = period_ns;
  const uint64_t window_base = RepaintWindowNsFromEnv(kDefaultRepaintWindowNs);
  compositor_->repaint_window_base_ns.store(window_base,
                                            std::memory_order_relaxed);
  compositor_->repaint_window_adapts = RepaintWindowAdaptsFromEnv();
  compositor_->repaint_window_ns.store(window_base, std::memory_order_relaxed);
  compositor_->effective_window_ns.store(window_base,
                                         std::memory_order_relaxed);
  PublishLatchLead();
  ihs::log::info(
      "[VulkanDrmBackend] repaint window {} us{}, for frames with a platform "
      "view",
      window_base / 1000,
      compositor_->repaint_window_adapts ? ", widened after a missed vblank"
                                         : ", fixed");
  if (primary_ != nullptr) {
    // The primary's reader takes this output's flip events off the shared fd
    // and hands each to OnFlipEvent here by its user_data; the primary's
    // flips pace the engine. On another card the events arrive on that card's
    // fd, so the first output there reads them, for every output on that
    // card.
    bool reads_own = other_card_;
    if (other_card_) {
      for (const auto& o : primary_->extra_outputs_) {
        // Itself is among them when its card was taken again.
        if (o.get() != this && o->other_card_ && o->compositor_ &&
            o->compositor_->device.fd() == compositor_->device.fd()) {
          reads_own = false;
          break;
        }
      }
    }
    if (reads_own) {
      StartFlipReader();
    }
    ihs::log::info(
        "[VulkanDrmBackend] view {} on {} connector {} crtc {}: {}x{}, flips "
        "on {}",
        view_id_, drm_device_, target.connector_name, target.crtc_id, width_,
        height_,
        reads_own
            ? "its own reader"
            : (other_card_ ? "that card's reader" : "the primary's reader"));
    CreateCursor(target.connector_id, target.mode);
    return true;
  }
  vsync_.SetPeriodNs(period_ns);
  vsync_.SetPaceToVblank(ivi::IVsyncProvider::PaceEnabledByEnv());
  vsync_.EnableProfile(profiling::FrameProfile::Enabled("IVI_VSYNC_PROFILE"),
                       "DrmVkVsync");
  StartFlipReader();

  CreateCursor(target.connector_id, target.mode);
  return true;
}

// The panel-sized buffers the GPU turns each frame into, made the way the
// setup probe settled and imported as the ring the scene scans out.
bool VulkanDrmBackend::CreateTurnTargets(CompositorState& c,
                                         std::string& err) const {
  c.ring_owner = std::make_unique<VkScanoutRing>();
  c.ring = c.ring_owner.get();
  for (size_t i = 0; i < CompositorState::kTurnTargets; ++i) {
    std::string turn_err;
    auto store = c.contiguous
                     ? drm_kms_vulkan::VulkanBackingStore::CreateImported(
                           physical_device_, device_, c.crtc_width,
                           c.crtc_height, VK_FORMAT_B8G8R8A8_UNORM, c.fourcc,
                           *c.contiguous, turn_err, has_drm_modifiers_)
                     : drm_kms_vulkan::VulkanBackingStore::Create(
                           physical_device_, device_, c.crtc_width,
                           c.crtc_height, VK_FORMAT_B8G8R8A8_UNORM, c.fourcc,
                           c.scanout_modifiers, turn_err);
    if (!store) {
      err = "turned scanout buffer allocation failed: " + turn_err;
      return false;
    }
    if (!c.ring->AddSlot(c.device, *store, c.fourcc)) {
      err = "turned scanout buffer framebuffer import failed";
      return false;
    }
    c.turn_targets.push_back(std::move(store));
  }
  return true;
}

void VulkanDrmBackend::CreateCursor(
    [[maybe_unused]] const uint32_t connector_id,
    [[maybe_unused]] const drmModeModeInfo& mode) {
#if HAVE_DRM_CURSOR
  // Self-committing HW cursor on the scanout CRTC's cursor plane. It commits on
  // its own (driven by seat pointer motion), NOT staged into the per-frame
  // scanout commit, so it stays responsive while the UI is idle. Failure is
  // non-fatal — the shell runs without an on-screen sprite. Built on
  // compositor_'s DRM device (master held above), so it lives in cursor_ and is
  // torn down before compositor_.
  // The cursor plane lives on the CRTC, so its bounds are the panel (mode)
  // size, not the (possibly rotation-swapped) render size. The seat transforms
  // pointer positions from render space into this panel space before placing
  // the sprite.
  auto cursor = homescreen::DrmCursor::Create(
      compositor_->device, scanout_crtc_id_, connector_id, mode, mode.hdisplay,
      mode.vdisplay, rotation_);
  if (cursor && primary_ != nullptr && cursor->commits_atomically()) {
    // An overlay, or blocking commits: an additional output draws its cursor
    // into the frame instead, so it takes no plane from the others' layers.
    cursor.reset();
  }
  if (cursor_) {
    // Its card was given up and taken again; the seat has a pointer to this
    // one.
    if (cursor) {
      cursor_->Attach(*cursor);
    } else {
      ihs::log::warn("[VulkanDrmBackend] view {}: its cursor plane is gone",
                     view_id_);
    }
    return;
  }
  cursor_ = std::move(cursor);
#endif
#if BUILD_COMPOSITOR
  // No plane to show a cursor on (no cursor plane, no free overlay -- an i.MX
  // 8M Plus LCDIF has only its primary), or the HW cursor turned off: draw it
  // into the frame instead, as drm_kms_egl's GlCursor does.
  if (!cursor_ && !composited_cursor_) {
    composited_cursor_ =
        homescreen::VulkanCursor::Create(physical_device_, device_);
    ihs::log::info(
        "[VulkanDrmBackend] view {}: no HW cursor plane; {}", view_id_,
        composited_cursor_ ? "drawing the cursor into the frame" : "no cursor");
  }
#elif HAVE_DRM_CURSOR
  if (!cursor_) {
    ihs::log::info("[VulkanDrmBackend] no HW cursor (disabled or unavailable)");
  }
#endif
}

FlutterVulkanImage VulkanDrmBackend::GetNextImageCb(
    void* /*user_data*/,
    const FlutterFrameInfo* frame_info) {
  FlutterVulkanImage img{};
  img.struct_size = sizeof(FlutterVulkanImage);
  img.image = 0;  // FlutterVulkanImageHandle is an opaque uint64, not a pointer
  img.format = VK_FORMAT_B8G8R8A8_UNORM;

  // Only the root-surface path reaches here. Skia with a compositor never asks
  // for a root image; Impeller does, and rejects an empty one outright
  // ("Invalid VkImage given by the embedder"), which fails rasterization.
  VulkanDrmBackend* self = s_active_.load(std::memory_order_acquire);
  if (self == nullptr || !self->compositor_) {
    return img;
  }
  const std::lock_guard<std::mutex> frame_lock(self->frame_mu_);
  CompositorState& c = *self->compositor_;
  const uint32_t w = frame_info != nullptr && frame_info->size.width > 0
                         ? frame_info->size.width
                         : c.width;
  const uint32_t h = frame_info != nullptr && frame_info->size.height > 0
                         ? frame_info->size.height
                         : c.height;
  const int slot = self->AcquireScanoutSlot(w, h);
  if (slot < 0) {
    return img;
  }
  c.root_slot = slot;
  return *c.slots[static_cast<size_t>(slot)].store->flutter_image();
}

bool VulkanDrmBackend::PresentImageCb(void* /*user_data*/,
                                      const FlutterVulkanImage* /*image*/) {
  VulkanDrmBackend* self = s_active_.load(std::memory_order_acquire);
  if (self == nullptr || !self->compositor_ || !self->compositor_->scene) {
    return false;
  }
  const std::lock_guard<std::mutex> frame_lock(self->frame_mu_);
  CompositorState& c = *self->compositor_;
  if (c.root_slot < 0) {
    return false;
  }
  const auto slot = static_cast<size_t>(c.root_slot);
  c.root_slot = -1;
  c.slots[slot].engine_owned = false;
  if (self->unplugged_.load(std::memory_order_acquire)) {
    self->HoldParkedFrame();
    return true;
  }
#if BUILD_COMPOSITOR
  // As at the top of the compositor path. Skipped here, a disposed platform
  // view's imports were queued and never freed: each one kept its memory and,
  // on a driver that holds an fd per import, that fd too.
  self->ReapDeferredDestroys();
#endif
  static const bool stage_profile_enabled =
      profiling::FrameProfile::Enabled("IVI_DRMVK_PROFILE");
  const uint64_t t0 = stage_profile_enabled ? MonotonicNs() : 0;
  // No layer stack on this path: the engine rendered the whole frame into the
  // one image, so there is nothing to composite over it.
  return self->PresentSlot(slot, nullptr, 0, t0);
}

bool VulkanDrmBackend::CreateBackingStoreCb(
    const FlutterBackingStoreConfig* config,
    FlutterBackingStore* out,
    void* user_data) {
  auto* self = static_cast<VulkanDrmBackend*>(user_data);
  VulkanDrmBackend* output = self->OutputForViewForTest(config->view_id);
  if (output == nullptr) {
    ihs::log::error("[VulkanDrmBackend] backing store for unknown view {}",
                    config->view_id);
    return false;
  }
  std::unique_lock<std::mutex> lock(self->outputs_mu_, std::defer_lock);
  if (output->other_card_) {
    lock.lock();
  }
  return output->CreateBackingStoreImpl(config, out);
}

bool VulkanDrmBackend::CollectBackingStoreCb(const FlutterBackingStore* store,
                                             void* user_data) {
  auto* self = static_cast<VulkanDrmBackend*>(user_data);
  // Looking for the owner reads every output.
  const std::lock_guard<std::mutex> lock(self->outputs_mu_);
  VulkanDrmBackend* owner = self->OwnerOfStore(store);
  return (owner != nullptr ? owner : self)->CollectBackingStoreImpl(store);
}

bool VulkanDrmBackend::PresentViewCb(const FlutterPresentViewInfo* info) {
  auto* self = static_cast<VulkanDrmBackend*>(info->user_data);
  VulkanDrmBackend* output = self->OutputForViewForTest(info->view_id);
  if (output == nullptr) {
    ihs::log::error("[VulkanDrmBackend] present for unknown view {}",
                    info->view_id);
    return false;
  }
  std::unique_lock<std::mutex> lock(self->outputs_mu_, std::defer_lock);
  if (output->other_card_) {
    lock.lock();
  }
  if (output != self) {
    // The engine set the ratio this view is laid out at on the primary, the
    // backend it knows; the layers' platform-view geometry needs it here.
    output->SetPresentPixelRatio(self->PresentPixelRatio());
  }
  return output->PresentLayersImpl(info->layers, info->layers_count);
}

VulkanDrmBackend* VulkanDrmBackend::OutputForViewForTest(
    const int64_t view_id) {
  if (view_id == view_id_) {
    return this;
  }
  for (auto& o : extra_outputs_) {
    if (o->view_id_ == view_id) {
      return o.get();
    }
  }
  return nullptr;
}

VulkanDrmBackend* VulkanDrmBackend::OwnerOfStore(
    const FlutterBackingStore* store) {
  const auto owns = [store](const CompositorState* c) {
    return c != nullptr && (c->key_to_slot.count(store->user_data) != 0 ||
                            std::any_of(c->retired.begin(), c->retired.end(),
                                        [store](const auto& r) {
                                          return r.get() == store->user_data;
                                        }));
  };
  if (owns(compositor_.get())) {
    return this;
  }
  for (auto& o : extra_outputs_) {
    if (owns(o->compositor_.get()) || o->IsOffscreen(store->user_data)) {
      return o.get();
    }
  }
  return nullptr;
}

// An engine without an Impeller render target for
// kFlutterBackingStoreTypeVulkan logs "Unimplemented", drops the frame, and
// collects the store again. It still calls present_layers, but with no layers
// -- measured: count=0 every frame, against count=1 carrying a Vulkan backing
// store on an engine that can. So it takes store after store and never presents
// one. Say so once, because the alternative is a black panel and no shell-level
// error (flutter/flutter#187525).
void VulkanDrmBackend::ReportIfEngineNeverPresents() {
  // Enough stores that a slow first frame cannot be mistaken for this. The ring
  // is small, so this is reached in well under a second of a stalled engine.
  constexpr uint32_t kStoresBeforeVerdict = 8;
  if (never_presents_reported_ || layers_presented_ ||
      ++backing_stores_created_ < kStoresBeforeVerdict) {
    return;
  }
  never_presents_reported_ = true;
  ihs::log::error(
      "[VulkanDrmBackend] the engine has taken {} backing stores and presented "
      "no layer from any of them. This engine cannot render Impeller into a "
      "Vulkan backing store, so nothing will reach the panel. Drop "
      "--drm-compositor planes to present through the root surface instead "
      "(platform-view layers then do not reach a KMS plane), or run without "
      "--enable-impeller.",
      backing_stores_created_);
}

bool VulkanDrmBackend::CreateBackingStoreImpl(
    const FlutterBackingStoreConfig* config,
    FlutterBackingStore* out) {
  const std::lock_guard<std::mutex> frame_lock(frame_mu_);
  const auto w = static_cast<uint32_t>(config->size.width);
  const auto h = static_cast<uint32_t>(config->size.height);
  if (!compositor_) {
    return CreateOffscreenStore(w, h, out);
  }
  ReportIfEngineNeverPresents();

  const int slot = AcquireScanoutSlot(w, h);
  if (slot < 0) {
    return false;
  }
  return FinishBackingStore(slot, out);
}

int VulkanDrmBackend::AcquireScanoutSlot(const uint32_t w, const uint32_t h) {
  CompositorState& c = *compositor_;
  if (c.draw_start_ns == 0) {
    c.draw_start_ns = MonotonicNs();
  }
  // The first frame drawn at a resolution just latched brings it in.
  if (const auto mode = PendingExtentMode();
      mode && std::make_pair(w, h) == RenderExtent(*mode)) {
    AdoptExtent(*mode);
  }
  // Reuse a ring slot that the engine has released and the scanout engine is no
  // longer scanning or about to scan; otherwise grow the ring.
  int slot = -1;
  for (size_t i = 0; i < c.slots.size(); ++i) {
    if (const auto& [store, engine_owned, scene_source] = c.slots[i];
        !engine_owned && !c.store_gate.Pending(store.get()) &&
        static_cast<int>(i) != c.scanning_slot &&
        static_cast<int>(i) != c.pending_slot &&
        std::find(c.plane_scanning_slots.begin(), c.plane_scanning_slots.end(),
                  i) == c.plane_scanning_slots.end() &&
        std::find(c.plane_pending_slots.begin(), c.plane_pending_slots.end(),
                  i) == c.plane_pending_slots.end() &&
        store->width() == w && store->height() == h) {
      slot = static_cast<int>(i);
      break;
    }
  }

  if (slot < 0) {
    // The plane path holds every store of the frame on screen and every
    // store of the frame waiting to flip, so its slots come on top of what
    // the engine cycles through: with one store per layer, a frame of four
    // layers holds eight.
    const size_t cap = CompositorState::kMaxRing +
                       c.plane_scanning_slots.size() +
                       c.plane_pending_slots.size();
    if (c.slots.size() >= cap) {
      ihs::log::error(
          "[VulkanDrmBackend] scanout ring exhausted ({} buffers); dropping "
          "frame",
          c.slots.size());
      return -1;
    }
    std::string err;
    // Whichever direction the setup probe settled on. Exported: allocate
    // against scanout_modifiers (see there), the driver picks one and reports
    // its per-plane layout. Imported: one linear buffer from the contiguous
    // heap, whose layout we state. Either way AddSlot imports the framebuffer
    // with store.modifier(), so the layout is honored end to end. Turned on the
    // GPU, a slot is only rendered and sampled, never scanned out: allocate it
    // for that, whichever direction the scanout went.
    auto store =
        c.turn ? drm_kms_vulkan::VulkanBackingStore::Create(
                     physical_device_, device_, w, h, VK_FORMAT_B8G8R8A8_UNORM,
                     c.fourcc, c.render_modifiers, err)
        : c.contiguous
            ? drm_kms_vulkan::VulkanBackingStore::CreateImported(
                  physical_device_, device_, w, h, VK_FORMAT_B8G8R8A8_UNORM,
                  c.fourcc, *c.contiguous, err, has_drm_modifiers_)
            : drm_kms_vulkan::VulkanBackingStore::Create(
                  physical_device_, device_, w, h, VK_FORMAT_B8G8R8A8_UNORM,
                  c.fourcc, c.scanout_modifiers, err);
    if (!store) {
      ihs::log::error("[VulkanDrmBackend] CreateBackingStore({}x{}): {}", w, h,
                      err);
      return -1;
    }
    if (c.turn) {
      // The ring holds the turn targets; slots are indexed on their own.
      slot = static_cast<int>(c.slots.size());
      c.key_to_slot[store.get()] = static_cast<size_t>(slot);
      c.slots.push_back({std::move(store), false, nullptr});
      ihs::log::info(
          "[VulkanDrmBackend] render ring grew to {} buffer(s) ({}x{}, {})",
          c.slots.size(), w, h,
          drm_kms_vulkan::DescribeModifier(c.slots.back().store->modifier()));
      return slot;
    }
    if (c.ring == nullptr) {
      c.ring_owner = std::make_unique<VkScanoutRing>();
      c.ring = c.ring_owner.get();
    }
    auto idx = c.ring->AddSlot(c.device, *store, c.fourcc);
    if (!idx) {
      ihs::log::error("[VulkanDrmBackend] scanout framebuffer import failed");
      return -1;
    }
    slot = static_cast<int>(*idx);
    c.key_to_slot[store.get()] = static_cast<size_t>(slot);
    c.slots.push_back({std::move(store), false});
    ihs::log::info(
        "[VulkanDrmBackend] scanout ring grew to {} buffer(s) ({}x{})",
        c.slots.size(), w, h);
  }

  return slot;
}

// Hand a slot the engine acquired back to it as a FlutterBackingStore.
bool VulkanDrmBackend::FinishBackingStore(const int slot,
                                          FlutterBackingStore* out) {
  CompositorState& c = *compositor_;
  auto& [store, engine_owned, scene_source] =
      c.slots[static_cast<size_t>(slot)];
  engine_owned = true;
  // Hand the engine an image in the layout it renders into. UNDEFINED as the
  // old layout discards the slot's prior contents — the engine fully repaints
  // each frame (avoid_backing_store_cache), so nothing is lost.
  HandOver(c, *store, out);
  return true;
}

void VulkanDrmBackend::HandOver(CompositorState& c,
                                const drm_kms_vulkan::VulkanBackingStore& store,
                                FlutterBackingStore* out) {
  SubmitImageBarrier(device_, c.barrier_pool, c.barrier_fence, graphics_queue_,
                     QueueMutex(),
                     ColorBarrier(store.image(), VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0,
                                  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT),
                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

  const void* key = &store;
  out->struct_size = sizeof(FlutterBackingStore);
  out->type = kFlutterBackingStoreTypeVulkan;
  out->user_data = const_cast<void*>(key);
  out->vulkan.struct_size = sizeof(FlutterVulkanBackingStore);
  out->vulkan.image = store.flutter_image();
  out->vulkan.user_data = const_cast<void*>(key);
  out->vulkan.destruction_callback = [](void*) {};
  // Not on an engine that cannot render Impeller into the store: it never
  // calls back, and no slot would come free.
  if (ihs::engine_switches::ImpellerActive() && EngineRendersImpeller()) {
    c.store_gate.Arm(key, out->vulkan);
  }
}

bool VulkanDrmBackend::IsOffscreen(const void* key) const {
  return std::any_of(
      offscreen_.begin(), offscreen_.end(),
      [key](const OffscreenStore& o) { return o.store.get() == key; });
}

bool VulkanDrmBackend::CreateOffscreenStore(const uint32_t w,
                                            const uint32_t h,
                                            FlutterBackingStore* out) {
  if (primary_ == nullptr || !primary_->compositor_) {
    return false;
  }
  // Not one the engine's GPU work is still in (Impeller, impeller_stores.h).
  const auto& gate = primary_->compositor_->store_gate;
  auto it =
      std::find_if(offscreen_.begin(), offscreen_.end(),
                   [w, h, &gate](const OffscreenStore& o) {
                     return !o.engine_owned && !gate.Pending(o.store.get()) &&
                            o.store->width() == w && o.store->height() == h;
                   });
  if (it == offscreen_.end()) {
    std::string err;
    auto store = drm_kms_vulkan::VulkanBackingStore::Create(
        physical_device_, device_, w, h, VK_FORMAT_B8G8R8A8_UNORM,
        scanout_fourcc_, offscreen_modifiers_, err);
    if (!store) {
      ihs::log::error("[VulkanDrmBackend] view {}: offscreen store {}x{}: {}",
                      view_id_, w, h, err);
      return false;
    }
    offscreen_.push_back({std::move(store), false});
    it = std::prev(offscreen_.end());
  }
  it->engine_owned = true;
  // Recorded with the primary's pool: both are the raster thread's.
  HandOver(*primary_->compositor_, *it->store, out);
  return true;
}

bool VulkanDrmBackend::CollectBackingStoreImpl(
    const FlutterBackingStore* store) {
  const std::lock_guard<std::mutex> frame_lock(frame_mu_);
  for (auto it = offscreen_.begin(); it != offscreen_.end(); ++it) {
    if (it->store.get() != store->user_data) {
      continue;
    }
    it->engine_owned = false;
    const bool another_idle = std::any_of(
        offscreen_.begin(), offscreen_.end(), [&it](const OffscreenStore& o) {
          return !o.engine_owned && o.store != it->store;
        });
    if (compositor_ || another_idle) {
      // The card is back and nothing else will draw into it, or one is enough
      // to draw frames nobody sees into.
      ihs::vulkan::QueueInterposer::DeviceWaitIdle(device_,
                                                   d().vkDeviceWaitIdle);
      offscreen_.erase(it);
    }
    return true;
  }
  if (!compositor_) {
    return false;
  }
  // Return the slot to the free pool; its image/framebuffer stay alive for
  // reuse and are released with the whole ring at teardown.
  if (const auto it = compositor_->key_to_slot.find(store->user_data);
      it != compositor_->key_to_slot.end()) {
    compositor_->slots[it->second].engine_owned = false;
  } else if (auto& retired = compositor_->retired; !retired.empty()) {
    const auto old = std::find_if(
        retired.begin(), retired.end(),
        [store](const auto& r) { return r.get() == store->user_data; });
    if (old != retired.end()) {
      ihs::vulkan::QueueInterposer::DeviceWaitIdle(device_,
                                                   d().vkDeviceWaitIdle);
      retired.erase(old);
    }
  }
  return true;
}

VsyncCallback VulkanDrmBackend::GetVsyncCallback() const {
  // IVI_DRMVK_VSYNC=0 disables the vsync_callback (wall-clock fallback) —
  // useful to bisect pacing or on hardware where PAGE_FLIP_EVENT delivery is
  // unreliable.
  static const bool enabled = []() {
    const char* env = std::getenv("IVI_DRMVK_VSYNC");
    return !(env != nullptr && env[0] == '0' && env[1] == '\0');
  }();
  return enabled ? &VsyncTrampoline : nullptr;
}

void VulkanDrmBackend::VsyncTrampoline(void* user_data, const intptr_t baton) {
  auto* state = static_cast<FlutterDesktopEngineState*>(user_data);
  if (state == nullptr || state->view_controller == nullptr ||
      state->view_controller->engine == nullptr) {
    return;
  }
  auto* engine_obj = state->view_controller->engine;
  auto* backend = dynamic_cast<VulkanDrmBackend*>(engine_obj->GetBackend());
  if (backend == nullptr) {
    return;
  }
  backend->SetVsyncBaton(engine_obj->GetFlutterEngine(), baton);
}

void VulkanDrmBackend::SetVsyncBaton(FLUTTER_API_SYMBOL(FlutterEngine) engine,
                                     const intptr_t baton) {
  engine_handle_.store(engine, std::memory_order_release);
  // The provider drains the baton inline for an idle pipeline (first frame /
  // wake) or parks it until the in-flight flip returns via DeliverVsync, using
  // our SetSourcePending() state; if the runner isn't wired yet it stays parked
  // and SetEngine's kick latch delivers it.
  vsync_.SubmitBaton(engine, baton);
}

void VulkanDrmBackend::ArmFlipRead() {
  CompositorState* c = compositor_.get();
  if (c == nullptr || !c->flip_fd.has_value()) {
    return;
  }
  c->flip_fd->async_wait(asio::posix::stream_descriptor::wait_read,
                         [this, c](const std::error_code& ec) {
                           if (ec) {
                             return;  // operation_aborted on teardown
                           }
                           // Routes to OnFlipEvent via the commit's user_data.
                           drmHandleEvent(c->device.fd(), &c->evctx);
                           ArmFlipRead();  // re-arm for the next vblank
                         });
}

#if defined(UNIT_TEST)
uint64_t VulkanDrmBackend::PresentedFramesForTest() const {
  return compositor_ ? compositor_->frame : 0;
}

bool VulkanDrmBackend::RotationOnPlaneForTest() const {
  return compositor_ && compositor_->rotation_on_plane;
}

bool VulkanDrmBackend::TurnedOnGpuForTest() const {
  return compositor_ && compositor_->turn.has_value();
}

uint64_t VulkanDrmBackend::CaughtUpForTest() const {
  return compositor_ ? compositor_->caught_up.load() : 0;
}

uint64_t VulkanDrmBackend::LastFlipNsForTest() const {
  return compositor_ ? compositor_->last_flip_ns.load(std::memory_order_acquire)
                     : 0;
}

void VulkanDrmBackend::ForgetCompositeTimeForTest() {
  if (compositor_) {
    compositor_->composite_ns = 0;
    if (compositor_->composite_fence >= 0) {
      ::close(compositor_->composite_fence);
      compositor_->composite_fence = -1;
    }
  }
}

uint64_t VulkanDrmBackend::LastHoldNsForTest() const {
  return compositor_ ? compositor_->last_hold_ns : 0;
}

void VulkanDrmBackend::SetRepaintWindowForTest(const uint64_t window_ns) {
  if (compositor_) {
    compositor_->repaint_window_base_ns.store(window_ns,
                                              std::memory_order_relaxed);
    compositor_->repaint_window_ns.store(window_ns, std::memory_order_relaxed);
    compositor_->effective_window_ns.store(window_ns,
                                           std::memory_order_relaxed);
    PublishLatchLead();
  }
}

bool VulkanDrmBackend::FlipPendingForTest() const {
  return compositor_ &&
         compositor_->flip_pending.load(std::memory_order_acquire);
}

size_t VulkanDrmBackend::PlaneSlotsHeldForTest() const {
  if (!compositor_) {
    return 0;
  }
  return compositor_->plane_scanning_slots.size() +
         compositor_->plane_pending_slots.size();
}

void VulkanDrmBackend::SetPlaneSlotsHeldForTest(const size_t scanning,
                                                const size_t pending) {
  if (!compositor_) {
    return;
  }
  compositor_->plane_scanning_slots.clear();
  compositor_->plane_pending_slots.clear();
  for (size_t i = 0; i < scanning; ++i) {
    compositor_->plane_scanning_slots.push_back(i);
  }
  for (size_t i = 0; i < pending; ++i) {
    compositor_->plane_pending_slots.push_back(scanning + i);
  }
}

void VulkanDrmBackend::SetFlipPendingForTest(const bool pending) {
  if (compositor_) {
    compositor_->flip_pending.store(pending, std::memory_order_release);
    vsync_.SetSourcePending(pending);
  }
}

void VulkanDrmBackend::SetFlipFenceForTest(const int fd) {
  if (compositor_) {
    compositor_->SetFlipFence(fd);
  }
}

int VulkanDrmBackend::DrmFdForTest() const {
  return compositor_ ? compositor_->device.fd() : -1;
}

uint64_t VulkanDrmBackend::PresentationSerialForTest() const {
  return compositor_
             ? compositor_->presentation_serial.load(std::memory_order_acquire)
             : 0;
}
#endif

void VulkanDrmBackend::StopFlipReaders() {
  if (compositor_) {
    compositor_->StopFlipReader();
  }
  // An additional output reads its own only on another card.
  for (auto& o : extra_outputs_) {
    if (o->compositor_) {
      o->compositor_->StopFlipReader();
    }
  }
}

void VulkanDrmBackend::StartFlipReader() {
  CompositorState& c = *compositor_;
  c.flip_ioc = std::make_unique<asio::io_context>(ASIO_CONCURRENCY_HINT_1);
  c.flip_work.emplace(asio::make_work_guard(*c.flip_ioc));
  c.flip_fd.emplace(*c.flip_ioc);
  c.flip_fd->assign(c.device.fd());
  ArmFlipRead();
  c.flip_thread = std::thread([&c]() { c.flip_ioc->run(); });
  c.flip_reader_running = true;
  ihs::log::info("[VulkanDrmBackend] vsync: page-flip reader on fd={}",
                 c.device.fd());
}

bool VulkanDrmBackend::VsyncProvider::IsSourcePending() const {
  return IVsyncProvider::IsSourcePending() &&
         !(backend_->compositor_ && backend_->compositor_->StillDrawing());
}

bool VulkanDrmBackend::VsyncProvider::StartsOverLatePresent() const {
  // The GPU was done with it just too late for this vblank.
  return backend_->compositor_ && backend_->compositor_->FlipFenced();
}

void VulkanDrmBackend::OnSessionPaused() {
  const std::lock_guard<std::mutex> lock(outputs_mu_);
  for (auto& o : extra_outputs_) {
    o->PauseOutput();
  }
  PauseOutput();
}

void VulkanDrmBackend::PauseOutput() {
  ihs::log::info("[VulkanDrmBackend] session paused (VT switch-out)");
  session_paused_.store(true, std::memory_order_release);
  CompositorState* c = compositor_.get();
  if (c == nullptr) {
    return;
  }
  // First, so that a present waiting for its flip lets go of the lock below.
  c->flip_pending.store(false, std::memory_order_release);
  c->WakeFlipWaiters();
  const std::lock_guard<std::mutex> lock(frame_mu_);
  // The event of a commit made before the revoke may come late or not at all,
  // so the latch it raised would otherwise stand until something else cleared
  // it. Both halves: this backend mirrors the latch into the provider, and
  // leaving either set keeps the next baton parked. Again under the lock: a
  // present that held it may have committed once more.
  c->flip_pending.store(false, std::memory_order_release);
  vsync_.SetSourcePending(false);
  // Let the layer sources drop fd-bound state before the kernel takes the fd
  // out from under them. Infallible per the LayerBufferSource contract.
  if (c->scene) {
    c->scene->on_session_paused();
  }
}

void VulkanDrmBackend::OnSessionResumed(const int new_fd) {
  OnSessionResumed(drm_device_, new_fd);
}

void VulkanDrmBackend::OnSessionResumed(const std::string_view device,
                                        const int new_fd) {
  const bool ours = homescreen::DrmSession::SameDevice(device, drm_device_);
  // The additional outputs first: those on this card commit on the same fd,
  // and the baton this resume hands back asks for a frame every view draws.
  bool other_card_back = false;
  {
    const std::lock_guard<std::mutex> lock(outputs_mu_);
    for (auto& o : extra_outputs_) {
      if (o->other_card_
              ? homescreen::DrmSession::SameDevice(device, o->drm_device_)
              : ours) {
        o->ResumeOutput(new_fd);
        other_card_back = other_card_back || o->other_card_;
      }
    }
  }
  if (ours) {
    ResumeOutput(new_fd);
  } else if (other_card_back) {
    // The primary's resume may have drawn its frame before this card came
    // back; that card's views need one of their own.
    KickFrameForModeChange();
  }
}

void VulkanDrmBackend::ResumeOutput(const int new_fd, const bool after_unplug) {
  if (after_unplug) {
    ihs::log::info(
        "[VulkanDrmBackend] output '{}' (view {}) is back; its next commit "
        "is a modeset",
        scanout_connector_name_, view_id_);
  } else {
    ihs::log::info("[VulkanDrmBackend] session resumed (VT switch-in, fd={})",
                   new_fd);
  }
  CompositorState* c = compositor_.get();
  if (c == nullptr) {
    // No slot state to reset, so nothing to order the flag behind -- but it
    // still has to come back, or the backend stays paused for good.
    session_paused_.store(false, std::memory_order_release);
    return;
  }
  // The raster thread may still be in a present that began before the pause: a
  // quick switch away and back takes less than one. Rebuilding the scene under
  // it crashes.
  std::unique_lock<std::mutex> lock(frame_mu_);
  // preserve-fd contract, as on the EGL side: per-fd state (FB ids, the
  // property cache, the scene's plane bindings) only survives if the fd did.
  if (c->device.fd() != new_fd) {
    ihs::log::error(
        "[VulkanDrmBackend] resume: fd changed ({} -> {}) — preserve-fd "
        "contract violated; per-fd state is stale and the next commit will "
        "likely fail",
        c->device.fd(), new_fd);
  }
  if (c->scene) {
    if (auto r = c->scene->on_session_resumed(c->device); !r) {
      ihs::log::error("[VulkanDrmBackend] resume: scene rebind failed ({})",
                      r.error().message());
    }
  }
  // The CRTC state went away with master. Make the next commit the same kind
  // the first one was -- blocking, ALLOW_MODESET, no flip event -- by putting
  // first_commit back, which is what re-establishes the mode. The slot
  // bookkeeping goes with it: nothing is scanning out any more.
  c->first_commit = true;
  c->plane_topology_changed = true;
  c->scanning_slot = -1;
  c->pending_slot = -1;
  c->turn_scanning = -1;
  c->turn_pending = -1;
  // The plane-layer path keeps its live stores in these two lists instead of
  // the single-plane indexes above, and AcquireScanoutSlot excludes both when
  // looking for a reusable slot. Master loss ended that scanout as surely as
  // the single-plane one, so leaving them populated reserves slots nothing is
  // using: with the ring full, every CreateBackingStoreImpl after a VT switch
  // fails with "scanout ring exhausted" instead of reusing a released buffer.
  c->plane_scanning_slots.clear();
  c->plane_pending_slots.clear();
  c->flip_pending.store(false, std::memory_order_release);
  vsync_.SetSourcePending(false);
  c->resumed = true;
  session_paused_.store(false, std::memory_order_release);
  // Returning the baton below can call into the engine.
  lock.unlock();
  // Getting a frame out of Flutter again is the whole point of resuming, and
  // there are two cases. A baton parked before the revoke has nothing coming to
  // return it -- the blocking re-modeset sends no event either -- so hand it
  // back. But if nothing was parked (an idle UI, or no vsync request in
  // flight), delivering nothing asks Flutter for nothing and the display just
  // stays dark: ScheduleFrame is what prompts a fresh request. The EGL backend
  // has had both halves since its own resume path was written; only having the
  // first is what left the screen black after a VT switch here.
  // Every branch says which it took: a resume that silently does neither leaves
  // the display dark with nothing in the log to say why, which is how this went
  // unexplained for three test cycles.
  if (primary_ != nullptr) {
    // The engine's baton and handle are the primary's, and its resume (or
    // OnSessionResumed, for another card) asks for the frame.
    return;
  }
  if (vsync_.DeliverParkedBaton()) {
    ihs::log::info("[VulkanDrmBackend] resume: drained pending baton");
  } else if (auto engine = engine_handle_.load(std::memory_order_acquire);
             engine == nullptr) {
    ihs::log::warn(
        "[VulkanDrmBackend] resume: no baton parked and no engine handle, so "
        "nothing will ask for a frame and the display stays dark");
  } else if (const FlutterEngineResult r = ScheduleFrameOnPlatform(engine);
             r != kSuccess) {
    ihs::log::warn("[VulkanDrmBackend] resume: ScheduleFrame failed (rc={})",
                   static_cast<int>(r));
  } else {
    ihs::log::info(
        "[VulkanDrmBackend] resume: ScheduleFrame requested (idle UI)");
  }
}

void VulkanDrmBackend::OnFlipEvent(const unsigned int sequence,
                                   const unsigned int tv_sec,
                                   const unsigned int tv_usec) {
  CompositorState* c = compositor_.get();
  if (c == nullptr) {
    return;
  }
  const uint64_t tv_ns = static_cast<uint64_t>(tv_sec) * 1'000'000'000ULL +
                         static_cast<uint64_t>(tv_usec) * 1000ULL;
  // The kernel still completes a flip that was in flight when the session was
  // paused, and its event can be read after the resume. Taken for the flip in
  // flight now, it would let the next commit go too early, and that one fails
  // with EBUSY. tv_ns is 0 on a driver without timestamps.
  if (const uint64_t resumed = c->resumed_ns.exchange(0);
      tv_ns != 0 && tv_ns < resumed) {
    return;
  }
  // A commit that missed the vblank it was meant for widens the window; one
  // on time eases it back. The present path republishes the latch lead.
  if (const FlipVerdict verdict =
          JudgeFlip(c->commit_target_ns.exchange(0), tv_ns, c->period_ns);
      verdict != FlipVerdict::kUnjudged && c->repaint_window_adapts) {
    const uint64_t was = c->repaint_window_ns.load(std::memory_order_relaxed);
    const uint64_t base =
        c->repaint_window_base_ns.load(std::memory_order_relaxed);
    const uint64_t now = AdaptRepaintWindowNs(was, base, c->period_ns,
                                              verdict == FlipVerdict::kMissed);
    c->repaint_window_ns.store(now, std::memory_order_relaxed);
    // Each widening (a miss; at most a few before the cap) and the return to
    // the base, not every step of the easing back.
    if (now > was) {
      ihs::log::info(
          "[VulkanDrmBackend] repaint window widened to {} us after a missed "
          "vblank",
          now / 1000);
    } else if (now != was && now == base) {
      ihs::log::info("[VulkanDrmBackend] repaint window back to {} us",
                     now / 1000);
    }
  }
  // Before the flag clears: a present waiting on it reads the vblank next.
  c->last_flip_ns.store(tv_ns, std::memory_order_release);
  // Once this flip is on record: the present it lets go commits the next frame,
  // which raises the source latch and names a serial of its own.
  const auto let_present_go = [c] {
    c->flip_pending.store(false, std::memory_order_release);
    c->WakeFlipWaiters();
  };
  if (primary_ != nullptr) {
    // An additional output: its flips are its view's clock (#966), and the
    // primary's flips alone return the engine's baton -- every view presents
    // off the same engine tick.
    ivi::ViewFrameClocks::Instance().Publish(view_id_, tv_ns, c->period_ns);
    PresentationTime shown;
    shown.ust_ns = tv_ns;
    shown.refresh_ns = c->period_ns;
    shown.msc = sequence;
    shown.flags = kPresentedVsync | kPresentedHwClock | kPresentedHwCompletion;
    c->presentation.Presented(
        c->presentation_serial.load(std::memory_order_acquire), shown);
    let_present_go();
    return;
  }
  vsync_.SetSourcePending(false);
  stall_->NoteFlip();  // progress, for the stall detector
  // The kernel's vblank timestamp for a flip the display completed.
  PresentationTime shown;
  shown.ust_ns = tv_ns;
  shown.refresh_ns = c->period_ns;
  shown.msc = sequence;
  shown.flags = kPresentedVsync | kPresentedHwClock | kPresentedHwCompletion;
  c->presentation.Presented(
      c->presentation_serial.load(std::memory_order_acquire), shown);
  // Motion-to-photon scanout endpoint (IVI_M2P_PROFILE). The cutoff is the
  // frame_start of the baton this flip presents; marshaled onto the platform
  // runner so it joins DrmSeat's RecordInput on the same thread.
  profiling::MarshalRecordPresent(
      platform_task_runner_.load(std::memory_order_acquire),
      GetMotionToPhoton(), tv_ns, vsync_.LastDeliveredFrameStartNs(), "drm-vk");
  let_present_go();
  vsync_.DeliverVsync(tv_ns);  // returns the baton, marshaled onto the runner
}

void VulkanDrmBackend::SetPlatformTaskRunner(TaskRunner* runner) {
  platform_task_runner_.store(runner, std::memory_order_release);
  vsync_.SetEngine(engine_handle_.load(std::memory_order_acquire), runner);

  // The detector lives on the same io_context as the flip reader, which is
  // running exactly when the present path has stopped.
  if (runner != nullptr && runner->GetIoContext() != nullptr) {
    stall_->Start(*runner->GetIoContext());
  }
}

void VulkanDrmBackend::BuildStallDetector() {
  // Both latches, not either. This backend mirrors flip_pending into the
  // provider's source_pending_, and SubmitBaton gates on the provider's copy:
  // clearing only flip_pending hands the waiting baton back and parks the next
  // one forever, which reads as a recovery in the log and leaves the display
  // just as stuck.
  stall_ = std::make_unique<StallDetector>(
      vsync_, session_paused_,
      [this]() {
        CompositorState* c = compositor_.get();
        if (c == nullptr) {
          return false;
        }
        const bool was_up =
            c->flip_pending.exchange(false, std::memory_order_acq_rel);
        vsync_.SetSourcePending(false);
        return was_up;
      },
      "VulkanDrmBackend",
      [this]() { return compositor_ && compositor_->StillDrawing(); },
      shutdown_guard::ExitOnFlipStall);
}

void VulkanDrmBackend::StopVsyncMonitor() {
  platform_task_runner_.store(nullptr, std::memory_order_release);

  // Before vsync_.Stop(): an async_wait left outstanding keeps the
  // io_context's worker thread from finishing.
  stall_->Stop();

  StopFlipReaders();
  vsync_.Stop();
  // Motion-to-photon session summary, on the platform thread (the same thread
  // the marshaled RecordInput/RecordPresent tasks ran on).
  if (m2p_enabled_) {
    m2p_.LogSessionSummary("drm-vk");
  }
}

// The layout the engine leaves a backing store in, and the normalization to
// what the scanout hand-off expects.
//
// Skia ends its render in COLOR_ATTACHMENT_OPTIMAL, which is what the barrier
// and the overlay blend below both declare as their source. Impeller ends in
// GENERAL: the embedder render target wraps the image as a swapchain image, and
// Impeller's render pass picks GENERAL as the final layout for those. Declaring
// the wrong old layout does not fail -- the contents simply become undefined --
// which shows as one good frame and then black.
//
// So normalize once, here, rather than teaching every consumer two layouts.
void NormalizeEngineOutputLayout(VkCommandBuffer cmd, VkImage image) {
  if (!ihs::engine_switches::ImpellerActive()) {
    return;
  }
  const VkImageMemoryBarrier barrier = ColorBarrier(
      image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
  d().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &barrier);
}

// The last thing recorded for a buffer the display is about to scan out: hand
// it over, so that the driver writes out what it kept compressed. The image is
// in GENERAL. Nothing takes it back: the next frame drawn into it discards what
// is there. Nothing to do for VK_NULL_HANDLE.
void VulkanDrmBackend::ReleaseToDisplay(const CompositorState& c,
                                        VkCommandBuffer cmd,
                                        VkImage image) const {
  if (image == VK_NULL_HANDLE || !has_drm_modifiers_ ||
      !ScanoutNeedsRelease(c.scanout_modifiers)) {
    return;
  }
  VkImageMemoryBarrier release =
      ColorBarrier(image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                   VK_ACCESS_MEMORY_WRITE_BIT, 0);
  release.srcQueueFamilyIndex = graphics_queue_family_;
  release.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
  d().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr,
                           0, nullptr, 1, &release);
}

int VulkanDrmBackend::SubmitScanoutBarrier(
    CompositorState& c,
    VkImage image,
    VkImageView view,
    uint32_t width,
    uint32_t height,
    const FlutterLayer** layers,
    size_t count,
    const std::vector<VkImage>* plane_images) {
  if (!c.explicit_sync) {
    // CPU-fence fallback: submit + block until the work retires, then the
    // caller marks the slot ready with no in-fence. (The HUD is folded only
    // into the explicit-sync path, where the scanout fence covers its draw.)
    //
    // The platform-view blend belongs here as much as it does on the explicit
    // path -- it is the same layer stack, and a compositor that drops it shows
    // black views. This branch used to return before reaching it, so any target
    // without IN_FENCE_FD composited the base backing store alone.
    SubmitOneShot(
        device_, c.barrier_pool, c.barrier_fence, graphics_queue_, QueueMutex(),
        [&](VkCommandBuffer cmd) {
          NormalizeEngineOutputLayout(cmd, image);
          bool composited = false;
#if BUILD_COMPOSITOR
          composited = CompositeOverlays(cmd, layers, count, image, view, width,
                                         height, c.frame, /*draw_cursor=*/true);
#endif
          // The blend's render pass ends in GENERAL, so when it runs it is
          // itself the transition and the barrier would repeat it from a layout
          // the image no longer has.
          if (!composited) {
            const VkImageMemoryBarrier barrier = ColorBarrier(
                image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                VK_ACCESS_MEMORY_READ_BIT);
            d().vkCmdPipelineBarrier(
                cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr,
                1, &barrier);
          }
          VkImage shown = image;
#if BUILD_COMPOSITOR
          // Turned on the GPU, what scans out is the turn target, drawn last.
          if (c.turn) {
            shown = RecordTurn(c, cmd, image)
                        ? c.turn_targets[c.turn_target]->image()
                        : VK_NULL_HANDLE;
          }
#endif
          ReleaseToDisplay(c, cmd, shown);
        },
        c.pending_acquire_waits);
    // This path blocks until the submit retires, so the imported semaphores
    // cannot outlive it and are freed here rather than against a ring slot.
    for (VkSemaphore sem : c.pending_acquire_waits) {
      d().vkDestroySemaphore(device_, sem, nullptr);
    }
    c.pending_acquire_waits.clear();
    return -1;
  }

  const size_t i = c.frame % CompositorState::kSyncRing;
  // The submit that last used ring entry i was kSyncRing frames ago and is long
  // retired (KMS scanned it out), so this wait never stalls — it only makes the
  // command buffer safe to re-record.
  d().vkWaitForFences(device_, 1, &c.sync_fence[i], VK_TRUE, UINT64_MAX);
  d().vkResetFences(device_, 1, &c.sync_fence[i]);
  // That fence covered the submit which waited on this slot's acquire
  // semaphores, so they are now safe to destroy. A SYNC_FD import is
  // single-use: the wait resets the semaphore to unsignaled, so none can be
  // reused across frames.
  for (VkSemaphore sem : c.acquire_waits[i]) {
    d().vkDestroySemaphore(device_, sem, nullptr);
  }
  c.acquire_waits[i].clear();
  c.pending_acquire_waits.clear();
  VkCommandBuffer cmd = c.sync_cmd[i];
  d().vkResetCommandBuffer(cmd, 0);
  VkCommandBufferBeginInfo bi{};
  bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  d().vkBeginCommandBuffer(cmd, &bi);

  // Barrier the engine's render (COLOR_ATTACHMENT_OPTIMAL) to GENERAL. When the
  // HUD will draw, make its writes ordered against the HUD render pass (a color
  // attachment read/write) instead of just flushing to scanout.
#if BUILD_HUD
  const bool hud_active = HudEnabled();
#else
  const bool hud_active = false;
#endif
  // Plane path: every store reaches scanout on its own plane, so there is
  // nothing to blend and each one only needs its writes made visible to KMS.
  if (plane_images != nullptr) {
    for (VkImage img : *plane_images) {
      NormalizeEngineOutputLayout(cmd, img);
      const VkImageMemoryBarrier pb = ColorBarrier(
          img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
          VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
          VK_ACCESS_MEMORY_READ_BIT);
      d().vkCmdPipelineBarrier(cmd,
                               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                               VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                               nullptr, 0, nullptr, 1, &pb);
      ReleaseToDisplay(c, cmd, img);
    }
    d().vkEndCommandBuffer(cmd);
    return SubmitSyncRing(c, i);
  }
  NormalizeEngineOutputLayout(cmd, image);
#if BUILD_COMPOSITOR
  // Blend the platform views and any Flutter overlay stores over the engine's
  // render, which is already resident in this image. The blend's render pass
  // consumes the image as a color attachment and declares GENERAL as its final
  // layout, so when it runs it *is* the transition and the explicit barrier
  // below would be a redundant second one from the wrong source layout.
  // With the HUD on the cursor waits for it: RecordHudCursor.
  const bool composited =
      CompositeOverlays(cmd, layers, count, image, view, width, height, c.frame,
                        /*draw_cursor=*/!hud_active);
#else
  const bool composited = false;
#endif
  if (!composited) {
    const VkImageMemoryBarrier barrier = ColorBarrier(
        image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        hud_active ? (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT)
                   : VK_ACCESS_MEMORY_READ_BIT);
    d().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             hud_active
                                 ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                                 : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &barrier);
  }

#if BUILD_HUD
  // Draw the HUD into the same command buffer (image is now GENERAL), so the
  // exported scanout fence covers it. Leaves the image in GENERAL.
  RecordHud(cmd, view, width, height, layers, count);
#if BUILD_COMPOSITOR
  if (hud_active) {
    RecordHudCursor(cmd, image, view, width, height, c.frame);
  }
#endif
#else
  (void)view;
  (void)width;
  (void)height;
  (void)layers;
  (void)count;
#endif
  VkImage shown = image;
#if BUILD_COMPOSITOR
  // Turned on the GPU, the finished frame -- HUD included, so it turns with
  // the picture -- is drawn into the turn target the scene scans out. Same
  // submit, so the exported fence covers it.
  if (c.turn) {
    shown = RecordTurn(c, cmd, image) ? c.turn_targets[c.turn_target]->image()
                                      : VK_NULL_HANDLE;
  }
#endif
  ReleaseToDisplay(c, cmd, shown);
  d().vkEndCommandBuffer(cmd);
  return SubmitSyncRing(c, i);
}

int VulkanDrmBackend::SubmitSyncRing(CompositorState& c, const size_t i) {
  VkCommandBuffer cmd = c.sync_cmd[i];
  // Producer acquire fences collected while recording: the blend samples those
  // images, so the wait belongs at the fragment stage. Ownership moves to the
  // slot before the submit is built, so pWaitSemaphores points at storage that
  // outlives the call rather than at a vector about to be moved from.
  c.acquire_waits[i] = std::move(c.pending_acquire_waits);
  c.pending_acquire_waits.clear();
  const std::vector<VkSemaphore>& waits = c.acquire_waits[i];
  const std::vector<VkPipelineStageFlags> wait_stages(
      waits.size(), VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

  VkSubmitInfo si{};
  si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  si.waitSemaphoreCount = static_cast<uint32_t>(waits.size());
  si.pWaitSemaphores = waits.empty() ? nullptr : waits.data();
  si.pWaitDstStageMask = waits.empty() ? nullptr : wait_stages.data();
  si.signalSemaphoreCount = 1;
  si.pSignalSemaphores = &c.sync_sem[i];
  int fd = -1;
  {
    const std::lock_guard<std::mutex> queue_lock(QueueMutex());
    if (d().vkQueueSubmit(graphics_queue_, 1, &si, c.sync_fence[i]) !=
        VK_SUCCESS) {
      return -1;
    }
    // Export the just-signaled semaphore as a sync_file. SYNC_FD export
    // transfers the payload out, resetting the semaphore for its next turn in
    // the ring. Done before the lock lets another submit onto the queue: on a
    // shared queue, some validation layers lose the export's implicit wait
    // when one lands in between, and report the ring's next signal of this
    // semaphore as a second signal without a wait. Validation workaround
    // only; exporting after the unlock is valid. VVL bug
    // KhronosGroup/Vulkan-ValidationLayers#11493, fixed by #11552 there
    // (2026-01, after 1.4.328).
    VkSemaphoreGetFdInfoKHR gfi{};
    gfi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
    gfi.semaphore = c.sync_sem[i];
    gfi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    if (d().vkGetSemaphoreFdKHR(device_, &gfi, &fd) != VK_SUCCESS) {
      return -1;
    }
  }
#if BUILD_COMPOSITOR
  // The submit just recorded is the one that samples the platform views, so
  // its sync_file is exactly "the compositor is done reading your buffer".
  // Publish it before the caller goes on to commit: a producer that submits
  // concurrently then finds a fence waiting rather than -1.
  PublishReleaseFence(fd);
#endif
  return fd;
}

#if BUILD_COMPOSITOR
void VulkanDrmBackend::PublishReleaseFence(const int sync_fd) {
  if (sync_fd < 0) {
    return;
  }
  for (const std::shared_ptr<ICompositorSurface>& surface : sampled_views_) {
    if (!surface) {
      continue;
    }
    // dup, not sync_fd itself: SetReleaseFenceFd takes ownership of what it is
    // given, and the caller closes sync_fd (and may hand it to IN_FENCE_FD).
    // Same shape as the EGL compositor's OUT_FENCE publish.
    const int fd = ::dup(sync_fd);
    if (fd < 0) {
      // Capture errno before logging, which may clobber it. A producer that
      // gets no fence throttles on its ring depth alone for this frame.
      const int dup_errno = errno;
      ihs::log::warn(
          "[VulkanDrmBackend] dup(scanout fence) failed (errno={}); this view "
          "releases on ring depth alone",
          dup_errno);
      continue;
    }
    surface->SetReleaseFenceFd(fd);  // takes ownership
  }
  sampled_views_.clear();
}
#endif

#if BUILD_HUD
bool VulkanDrmBackend::HudEnabled() {
  if (!hud_checked_) {
    hud_checked_ = true;
    const VulkanDrmBackend& configured =
        primary_ != nullptr ? *primary_ : *this;
    hud_enabled_ =
        std::getenv("IVI_HUD") != nullptr || configured.hud_config_enable_;
  }
  return hud_enabled_;
}

bool VulkanDrmBackend::RecordHud(VkCommandBuffer cmd,
                                 VkImageView view,
                                 uint32_t width,
                                 uint32_t height,
                                 const FlutterLayer** layers,
                                 size_t count) {
  if (!HudEnabled() || hud_init_failed_) {
    return false;
  }
  if (!hud_) {
    std::string err;
    hud_ = ihs::hud::VulkanHud::Create(
        instance_, physical_device_, device_, graphics_queue_family_,
        graphics_queue_, reinterpret_cast<void*>(d().vkGetInstanceProcAddr),
        VK_FORMAT_B8G8R8A8_UNORM, CompositorState::kSyncRing, err);
    if (!hud_) {
      hud_init_failed_ = true;
      ihs::log::warn("[VulkanDrmBackend] view {}: HUD unavailable ({})",
                     view_id_, err);
      return false;
    }
    hud_->SetConfig(primary_ != nullptr ? primary_->hud_config_ : hud_config_);
    hud_->SetOpen(true);
    ihs::log::info("[VulkanDrmBackend] view {}: debug HUD enabled", view_id_);
  }

  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const uint64_t now_ns = static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
                          static_cast<uint64_t>(ts.tv_nsec);
  float dt_s = 1.0f / 60.0f;
  if (hud_last_present_ns_ != 0 && now_ns > hud_last_present_ns_) {
    const uint64_t dt = now_ns - hud_last_present_ns_;
    dt_s = static_cast<float>(dt) / 1e9f;
    hud_interval_ms_[hud_interval_head_] = static_cast<float>(dt) / 1e6f;
    hud_interval_head_ = (hud_interval_head_ + 1) % hud_interval_ms_.size();
    if (hud_interval_count_ < hud_interval_ms_.size()) {
      ++hud_interval_count_;
    }
  }
  hud_last_present_ns_ = now_ns;

  ihs::hud::HudStats stats{};
  if (hud_interval_count_ > 0) {
    float sum = 0.0f;
    float worst = 0.0f;
    for (uint32_t i = 0; i < hud_interval_count_; ++i) {
      sum += hud_interval_ms_[i];
      worst = std::max(worst, hud_interval_ms_[i]);
    }
    stats.frame_ms = sum / static_cast<float>(hud_interval_count_);
    stats.frame_max_ms = worst;
    stats.fps = stats.frame_ms > 0.0f ? 1000.0f / stats.frame_ms : 0.0f;
  }
  stats.dmabuf_present = true;  // DRM Vulkan always scans out the dma-buf slot
  stats.explicit_sync = true;   // this path is explicit-sync only
  const uint32_t refresh_ns =
      compositor_ ? compositor_->period_ns.load(std::memory_order_acquire) : 0;
  stats.target_fps =
      refresh_ns > 0 ? 1e9f / static_cast<float>(refresh_ns) : 60.0f;

  std::vector<ihs::hud::HudViewSample> views;
  for (size_t i = 0; layers != nullptr && i < count; ++i) {
    const FlutterLayer* layer = layers[i];
    if (layer != nullptr &&
        layer->type == kFlutterLayerContentTypePlatformView &&
        layer->platform_view != nullptr) {
      views.push_back({layer->platform_view->identifier,
                       static_cast<uint32_t>(layer->size.width),
                       static_cast<uint32_t>(layer->size.height),
                       /*dmabuf=*/true});
    }
  }

  hud_->Render(cmd, view, width, height, dt_s, stats, views);
  return true;
}

#if BUILD_COMPOSITOR
void VulkanDrmBackend::RecordHudCursor(VkCommandBuffer cmd,
                                       VkImage image,
                                       VkImageView view,
                                       const uint32_t width,
                                       const uint32_t height,
                                       const uint64_t frame) {
  if (composited_cursor_ == nullptr || !composited_cursor_->Showing() ||
      hud_cursor_compositor_failed_) {
    return;
  }
  if (!hud_cursor_compositor_) {
    std::string err;
    hud_cursor_compositor_ = wl_vulkan::LayerCompositor::Create(
        device_, VK_FORMAT_B8G8R8A8_UNORM, err,
        wl_vulkan::LayerCompositor::ContentMode::kPreserve, physical_device_);
    if (!hud_cursor_compositor_) {
      hud_cursor_compositor_failed_ = true;
      ihs::log::error(
          "[VulkanDrmBackend] view {}: no cursor while the HUD is on ({})",
          view_id_, err);
      return;
    }
  }
  if (!composited_cursor_->Prepare(cmd, frame)) {
    return;
  }
  // The HUD left the image in GENERAL; the pass loads it as an attachment and
  // ends in GENERAL again.
  const VkImageMemoryBarrier barrier = ColorBarrier(
      image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
  d().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &barrier);
  if (hud_cursor_compositor_->BeginFrame(cmd, view, width, height, frame)) {
    composited_cursor_->Draw(*hud_cursor_compositor_, cmd);
    wl_vulkan::LayerCompositor::EndFrame(cmd);
    return;
  }
  // No pass ran to put the layout back.
  const VkImageMemoryBarrier back = ColorBarrier(
      image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT);
  d().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr,
                           0, nullptr, 1, &back);
}
#endif
#endif  // BUILD_HUD

#if BUILD_COMPOSITOR
void VulkanDrmBackend::RegisterCompositorSurface(
    const FlutterPlatformViewIdentifier id,
    std::shared_ptr<ICompositorSurface> surface) {
  // Every output knows every platform view: which view shows one is up to
  // each frame's layers (#965).
  for (auto& o : extra_outputs_) {
    o->KeepSurface(id, surface);
  }
  KeepSurface(id, std::move(surface));
}

void VulkanDrmBackend::KeepSurface(
    const FlutterPlatformViewIdentifier id,
    std::shared_ptr<ICompositorSurface> surface) {
  const std::lock_guard<std::mutex> lock(compositor_surfaces_mu_);
  compositor_surfaces_[id] = std::move(surface);
}

void VulkanDrmBackend::UnregisterCompositorSurface(
    const FlutterPlatformViewIdentifier id) {
  for (auto& o : extra_outputs_) {
    const std::lock_guard<std::mutex> lock(o->compositor_surfaces_mu_);
    o->compositor_surfaces_.erase(id);
  }
  const std::lock_guard<std::mutex> lock(compositor_surfaces_mu_);
  compositor_surfaces_.erase(id);
}

void VulkanDrmBackend::ResizeCompositorSurface(
    const FlutterPlatformViewIdentifier id,
    const int32_t width,
    const int32_t height) {
  std::shared_ptr<ICompositorSurface> surface;
  {
    const std::lock_guard<std::mutex> lock(compositor_surfaces_mu_);
    if (const auto it = compositor_surfaces_.find(id);
        it != compositor_surfaces_.end()) {
      surface = it->second;
    }
  }
  // Called without the lock held: OnResize reaches into the plugin, which may
  // call back into the registry.
  if (surface) {
    surface->OnResize(width, height);
  }
}

void VulkanDrmBackend::CollectAcquireWait(CompositorState& c,
                                          ICompositorSurface* surface,
                                          const size_t layer) {
  const int fd = surface->TakeLayerAcquireFenceFd(layer);
  if (fd < 0) {
    return;  // implicit-sync producer: it stalled before submitting
  }
  // A SYNC_FD import is necessarily temporary, and the semaphore is reset to
  // unsignaled once waited -- so it is single-use and retired with the slot.
  if (d().vkImportSemaphoreFdKHR == nullptr) {
    ::close(fd);
    return;
  }
  VkSemaphore sem = VK_NULL_HANDLE;
  VkSemaphoreCreateInfo sci{};
  sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
  if (d().vkCreateSemaphore(device_, &sci, nullptr, &sem) != VK_SUCCESS) {
    ::close(fd);
    return;
  }
  VkImportSemaphoreFdInfoKHR ii{};
  ii.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR;
  ii.semaphore = sem;
  ii.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
  ii.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
  ii.fd = fd;  // consumed by a successful import; still ours on failure
  if (d().vkImportSemaphoreFdKHR(device_, &ii) != VK_SUCCESS) {
    ::close(fd);
    d().vkDestroySemaphore(device_, sem, nullptr);
    return;
  }
  c.pending_acquire_waits.push_back(sem);
}

void VulkanDrmBackend::ApplyPlaneClaims(CompositorState& c) {
  if (plane_claims_ && c.scene) {
    const std::vector<uint32_t> others = plane_claims_->HeldByOthers(this);
    c.scene->set_planes_claimed_elsewhere(
        drm::span<const uint32_t>(others.data(), others.size()));
  }
}

void VulkanDrmBackend::NoteArmedPlanes(const drm::scene::CommitReport& report) {
  if (!plane_claims_) {
    return;
  }
  std::vector<uint32_t> armed;
  for (const auto& p : report.placements) {
    if (p.plane_id != 0) {
      armed.push_back(p.plane_id);
    }
  }
  plane_claims_->Set(this, std::move(armed));
}

size_t VulkanDrmBackend::PlaneBudget() const {
  // Every plane on the CRTC can take a layer -- the scene puts one small
  // enough on a cursor plane -- except the cursor plane the pointer holds.
  const size_t reserved = cursor_ != nullptr ? 1 : 0;
  return crtc_plane_count_ > reserved ? crtc_plane_count_ - reserved : 0;
}

std::pair<size_t, size_t> VulkanDrmBackend::FramePlaneDemand(
    const FlutterLayer** layers,
    const size_t count) {
  // A plane per backing store and per layer of each platform view. An upper
  // bound: a layer that turns out to be off screen takes none.
  size_t needed = 0;
  size_t shape = count;
  // Through int64: an offset can be negative, and converting a negative double
  // straight to an unsigned type is undefined.
  const auto bits = [](const double v) {
    return static_cast<uint64_t>(static_cast<int64_t>(v));
  };
  for (size_t i = 0; i < count; ++i) {
    const FlutterLayer* fl = layers[i];
    if (fl == nullptr) {
      continue;
    }
    shape = MixShape(shape, static_cast<uint64_t>(fl->type));
    shape = MixShape(shape, (bits(fl->offset.x) << 32U) ^ bits(fl->offset.y));
    shape =
        MixShape(shape, (bits(fl->size.width) << 32U) ^ bits(fl->size.height));
    if (fl->type == kFlutterLayerContentTypeBackingStore) {
      ++needed;
      continue;
    }
    if (fl->type != kFlutterLayerContentTypePlatformView ||
        fl->platform_view == nullptr) {
      continue;
    }
    std::shared_ptr<ICompositorSurface> surface;
    {
      const std::lock_guard<std::mutex> lock(compositor_surfaces_mu_);
      if (const auto it =
              compositor_surfaces_.find(fl->platform_view->identifier);
          it != compositor_surfaces_.end()) {
        surface = it->second;
      }
    }
    const size_t n = surface ? surface->GetLayerCount() : 0;
    needed += n;
    shape =
        MixShape(shape, static_cast<uint64_t>(fl->platform_view->identifier));
    shape = MixShape(shape, n);
  }
  return {needed, shape};
}

void VulkanDrmBackend::ScheduleDeferredDestroy(std::function<void()> fn) {
  if (!fn) {
    return;
  }
  const std::lock_guard<std::mutex> lock(deferred_destroy_mu_);
  // A margin of presents past every slot of the scanout ring: a frame that
  // bound the resource has been submitted by then, and its fence waited when
  // its slot came round again. Reaped at the top of present, so no frame is
  // mid-record.
  deferred_destroys_.emplace_back(deferred_epoch_ + 6, std::move(fn));
}

void VulkanDrmBackend::ReapDeferredDestroys() {
  std::vector<std::function<void()>> ready;
  {
    const std::lock_guard<std::mutex> lock(deferred_destroy_mu_);
    ++deferred_epoch_;
    for (auto it = deferred_destroys_.begin();
         it != deferred_destroys_.end();) {
      if (deferred_epoch_ >= it->first) {
        ready.push_back(std::move(it->second));
        it = deferred_destroys_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& fn : ready) {
    fn();  // outside the lock: frees an import through the host's importer
  }
}

void VulkanDrmBackend::RunAllDeferredDestroys() {
  std::vector<std::pair<uint64_t, std::function<void()>>> all;
  {
    const std::lock_guard<std::mutex> lock(deferred_destroy_mu_);
    all.swap(deferred_destroys_);
  }
  for (auto& [epoch, fn] : all) {
    fn();
  }
}

#endif  // BUILD_COMPOSITOR

// Both present paths stage a serial -- the plane path and the root-surface ring
// -- so these sit outside the compositor guard, with their declarations.
uint64_t VulkanDrmBackend::StagePresentation(CompositorState& c) {
  const uint64_t serial =
      c.presentation_serial.load(std::memory_order_relaxed) + 1;
  c.presentation.Commit(serial);
  // Both before the ioctl. See the header: published afterwards, an early event
  // names serial-1 and the offset never closes.
  c.presentation_serial.store(serial, std::memory_order_release);
  return serial;
}

void VulkanDrmBackend::WithdrawPresentation(CompositorState& c,
                                            const uint64_t serial) {
  // Unpublish first, then give the notes back: a flip racing this reads
  // serial-1, which is the frame on screen.
  c.presentation_serial.store(serial - 1, std::memory_order_release);
  c.presentation.Withdraw(serial);
}

void VulkanDrmBackend::SettlePresentation(CompositorState& c,
                                          const uint64_t serial,
                                          const bool blocking) {
  if (blocking) {
    // A blocking commit has taken effect when it returns and sends no event.
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    PresentationTime now;
    now.ust_ns = static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
                 static_cast<uint64_t>(ts.tv_nsec);
    now.refresh_ns = c.period_ns;
    c.presentation.Presented(serial, now);
  }
}

#if BUILD_COMPOSITOR

void VulkanDrmBackend::DropPlaneLayers(CompositorState& c) {
  c.plane_plan_sig_valid = false;
  for (const void* key : c.plane_layer_keys) {
    if (auto* layer = c.scene->find_by_identity_tag(const_cast<void*>(key))) {
      c.scene->remove_layer(layer->handle());
    }
  }
  c.plane_layer_keys.clear();
  c.pv_layer_tags.Clear();
}

// Hand @p db's planes and acquire fence to @p pool. The fence rides the
// submit so the display engine waits on the producer rather than the CPU;
// import_fd dups, so the caller still owns its fds.
namespace {
void SubmitPvPool(drm::scene::ExternalDmaBufPool* pool,
                  const ICompositorSurface::Dmabuf& db) {
  const uint32_t np = db.plane_count < 4 ? db.plane_count : 4;
  std::array<drm::scene::ExternalPlaneInfo, 4> planes{};
  for (uint32_t p = 0; p < np; ++p) {
    planes[p] =
        drm::scene::ExternalPlaneInfo{db.fd[p], db.offset[p], db.stride[p]};
  }
  std::optional<drm::sync::SyncFence> acquire;
  if (db.acquire_fence_fd >= 0) {
    if (auto f = drm::sync::SyncFence::import_fd(db.acquire_fence_fd); f) {
      acquire = std::move(f.value());
    } else {
      ihs::log::warn(
          "[VulkanDrmBackend] pv acquire-fence import failed ({}); implicit "
          "sync this frame",
          f.error().message());
    }
  }
  // Keyed by ScanoutKey, not the bare id: a retired id submitted again for new
  // memory must be imported afresh, not scanned out through the old
  // framebuffer.
  pool->submit(
      ICompositorSurface::ScanoutKey(db.buffer_id, db.generation),
      drm::span<const drm::scene::ExternalPlaneInfo>(planes.data(), np),
      std::move(acquire));
}

// Close every fd @p db owns, each distinct one once.
void CloseDmabufFds(ICompositorSurface::Dmabuf* db) {
  for (int& pfd : db->fd) {
    if (pfd < 0) {
      continue;
    }
    const int fd = pfd;
    ::close(fd);
    for (int& other : db->fd) {
      if (other == fd) {
        other = -1;
      }
    }
  }
  if (db->acquire_fence_fd >= 0) {
    ::close(db->acquire_fence_fd);
    db->acquire_fence_fd = -1;
  }
}

}  // namespace

bool VulkanDrmBackend::ReconcilePlatformViewLayers(
    CompositorState& c,
    const FlutterLayer& fl,
    int& z_index,
    std::vector<const void*>& present) {
  std::shared_ptr<ICompositorSurface> surface;
  {
    const std::lock_guard<std::mutex> lock(compositor_surfaces_mu_);
    if (const auto it = compositor_surfaces_.find(fl.platform_view->identifier);
        it != compositor_surfaces_.end()) {
      surface = it->second;
    }
  }
  if (!surface) {
    return false;
  }
  // The size the view was laid out at, not the drawn size: a view under a
  // scale keeps its buffer size and the plane scales it, so a scale animation
  // does not resize the producer every frame.
  const FlutterSize content =
      ihs::platform_view::ContentSize(fl, PresentPixelRatio());
  surface->OnResize(static_cast<int32_t>(content.width),
                    static_cast<int32_t>(content.height));

  // Drop the framebuffers the pools cached for buffers the producer retired.
  // A key is cached by whichever layer showed the buffer, and retiring an
  // unknown key is a no-op, so every layer's pool is told.
  if (const auto retired = surface->TakeRetiredScanoutKeys();
      !retired.empty()) {
    for (void* tag : c.pv_layer_tags.TagsOf(surface.get())) {
      auto* layer = c.scene->find_by_identity_tag(tag);
      auto* pool =
          layer != nullptr
              ? dynamic_cast<drm::scene::ExternalDmaBufPool*>(&layer->source())
              : nullptr;
      if (pool != nullptr) {
        for (const std::uintptr_t key : retired) {
          pool->retire(key);
        }
      }
    }
  }

  // A turned or mirrored view covers a rect of its own, not the one the engine
  // gives its layer: under a quarter turn its width and height swap.
  const std::optional<ihs::platform_view::TurnedView> turned =
      ihs::platform_view::TurnedViewOf(fl, PresentPixelRatio());
  const RectI view = turned ? turned->rect
                            : RectI{static_cast<int32_t>(fl.offset.x),
                                    static_cast<int32_t>(fl.offset.y),
                                    static_cast<int32_t>(fl.size.width),
                                    static_cast<int32_t>(fl.size.height)};
  // Each layer's plane is cropped to the view's clip.
  const std::optional<RectI> clip =
      turned ? turned->clip : ihs::platform_view::ClipRectOf(fl);
  // And shown at the view's opacity, through the plane's "alpha". A plane
  // without one would show the view opaque, so then the blend draws it.
  const float alpha = ihs::platform_view::OpacityOf(fl);
  if (alpha < 1.0f && !plane_formats_.AllHaveAlpha()) {
    return false;
  }
  // A plane has no rounded corners: a view whose rounded clip cuts into it,
  // or with a clip that is not a rect on screen, is drawn by the blend, which
  // has them. Nor does it turn by any angle or skew, so a view under a
  // rotation, skew or perspective is drawn by the blend too. A view turned by
  // a multiple of 90 degrees or mirrored is still a rect; its plane turns the
  // buffer, where the plane can (the allocator leaves it to the blend where
  // not).
  if (ihs::platform_view::RoundedClipOf(fl) ||
      ihs::platform_view::ClipShapesOf(fl) ||
      (ihs::platform_view::IsTransformed(fl) && !turned)) {
    return false;
  }
  const auto plane_alpha =
      static_cast<uint16_t>(std::lround(static_cast<double>(alpha) * 0xFFFF));
  // One scene layer per layer of the view, bottom to top, each on a plane of
  // its own.
  const size_t count = surface->GetLayerCount();
  for (size_t li = 0; li < count; ++li) {
    ICompositorSurface::LayerDmabuf ld{};
    const auto state = surface->GetLayerDmabuf(li, &ld);
    // Every populated fd in ld.dmabuf is ours now; the pool dups what it
    // keeps.
    ICompositorSurface::Dmabuf& db = ld.dmabuf;
    const bool have_db = state == ICompositorSurface::DmabufState::kFrame;
    // A new frame no plane scans out in its format goes to the blend; tell
    // the producer which formats would not (or that its fits). Not a
    // bottom-up frame: no format puts that on a plane.
    if (have_db && !db.bottom_up) {
      plane_formats_.Hint(
          surface->GetPresentationSink().get(), ld.layer_id,
          ld.geometry.opaque ? OpaqueScanoutFourcc(db.fourcc) : db.fourcc,
          db.modifier);
    }
    // A bottom-up frame is never scanned out: a plane would show it upside
    // down, and reflecting it is not something every display controller does
    // safely. Hand the plane's copy back and let the blend sample it flipped.
    // The same for a buffer the display would not read as the producer writes
    // it (see ScanoutMemory).
    if (have_db && (db.bottom_up || !scanout_memory_.Scans(db))) {
      surface->OnScanoutRelease(db.buffer_id);
      CloseDmabufFds(&db);
      return false;
    }
    void* tag = c.pv_layer_tags.Get(surface.get(), ld.layer_id);
    auto* layer = c.scene->find_by_identity_tag(tag);
    auto* pool =
        layer != nullptr
            ? dynamic_cast<drm::scene::ExternalDmaBufPool*>(&layer->source())
            : nullptr;
    if (layer != nullptr && pool == nullptr) {
      CloseDmabufFds(&db);
      return false;
    }
    if (!have_db && (layer == nullptr ||
                     state != ICompositorSurface::DmabufState::kNoNewFrame)) {
      // A layer with nothing to show yet, or new content a plane cannot take:
      // let the blend path handle the frame. No new frame on a layer that has
      // one is flow control, not a failure -- the plane keeps scanning what it
      // already has.
      return false;
    }

    uint32_t buf_w = have_db ? db.width : ld.buffer_width;
    uint32_t buf_h = have_db ? db.height : ld.buffer_height;
    if ((buf_w == 0 || buf_h == 0) && pool != nullptr) {
      buf_w = pool->format().width;
      buf_h = pool->format().height;
    }
    if (buf_w == 0 || buf_h == 0) {
      // A frame with no extent cannot be imported, let alone placed.
      if (have_db) {
        surface->OnScanoutRelease(db.buffer_id);
        CloseDmabufFds(&db);
      }
      return false;
    }
    LayerPlane place;
    if (!PlaceLayerOnPlane(
            ld.geometry.src,
            turned
                ? ihs::platform_view::TurnedLayerDst(*turned, ld.geometry.dst)
                : ld.geometry.dst,
            turned ? ComposeTurn(ld.geometry.transform, turned->turn)
                   : ld.geometry.transform,
            buf_w, buf_h, view, &place, clip ? &*clip : nullptr)) {
      // Nothing of it shows: no plane for it this present (a layer already in
      // the scene is pruned), and a frame it was handed goes straight back.
      if (have_db) {
        surface->OnScanoutRelease(db.buffer_id);
        CloseDmabufFds(&db);
      }
      continue;
    }
    present.push_back(tag);
    const drm::planes::Rect dst{place.dst.x, place.dst.y,
                                static_cast<uint32_t>(place.dst.w),
                                static_cast<uint32_t>(place.dst.h)};
    const drm::scene::FixedRect src{place.src.x, place.src.y, place.src.w,
                                    place.src.h};
    const std::optional<int> zpos(primary_zpos_ + z_index);
    ++z_index;
    const uint32_t fourcc =
        have_db
            ? (ld.geometry.opaque ? OpaqueScanoutFourcc(db.fourcc) : db.fourcc)
            : (pool != nullptr ? pool->format().drm_fourcc : 0);
    c.pv_plan_sig = MixShape(c.pv_plan_sig, reinterpret_cast<uintptr_t>(tag));
    c.pv_plan_sig =
        MixShape(c.pv_plan_sig, (uint64_t{place.src.x} << 32U) | place.src.y);
    c.pv_plan_sig =
        MixShape(c.pv_plan_sig, (uint64_t{place.src.w} << 32U) | place.src.h);
    c.pv_plan_sig = MixShape(
        c.pv_plan_sig, (uint64_t{static_cast<uint32_t>(place.dst.x)} << 32U) |
                           static_cast<uint32_t>(place.dst.y));
    c.pv_plan_sig = MixShape(
        c.pv_plan_sig, (uint64_t{static_cast<uint32_t>(place.dst.w)} << 32U) |
                           static_cast<uint32_t>(place.dst.h));
    c.pv_plan_sig =
        MixShape(c.pv_plan_sig, (uint64_t{place.rotation} << 32U) | fourcc);
    c.pv_plan_sig = MixShape(c.pv_plan_sig, plane_alpha);

    // The pool caches one fb_id per producer buffer and hands each back
    // through on_release. drm-cxx fires that at displacement rather than at
    // flip, so park it until the next flip completes instead of returning the
    // producer a slot KMS is still scanning.
    const auto make_pool = [&c, &surface, &db, fourcc] {
      drm::scene::ExternalDmaBufPool::Options opts{};
      opts.on_release = [&c, surface](
                            std::uintptr_t rkey,
                            std::optional<drm::sync::SyncFence> release_fence) {
        drm::sync::SyncFence fence;
        if (release_fence.has_value()) {
          fence = std::move(*release_fence);
        }
        const std::scoped_lock lock(c.deferred_releases_mu);
        c.deferred_releases.push_back({surface, rkey, std::move(fence)});
      };
      return drm::scene::ExternalDmaBufPool::create(
          c.device, db.width, db.height, fourcc, db.modifier, std::move(opts));
    };

    if (layer != nullptr) {
      layer->set_src_rect_fixed_if_changed(src);
      layer->set_dst_rect_if_changed(dst);
      layer->set_rotation_if_changed(place.rotation);
      layer->set_zpos_if_changed(zpos);
      // Only once the view has faded: an opaque view's commits stay as
      // they were. After that, every change, back to opaque included.
      if (plane_alpha != 0xFFFF || layer->alpha_was_explicitly_set()) {
        layer->set_alpha_if_changed(plane_alpha);
      }
      if (!have_db) {
        continue;
      }
      if (pool->format().width != db.width ||
          pool->format().height != db.height ||
          pool->format().drm_fourcc != fourcc ||
          pool->format().modifier != db.modifier) {
        // The buffer's geometry or format changed: swap in a pool for the new
        // one in place, keeping the layer's plane, rather than scanning the new
        // memory out through a framebuffer made for the old.
        auto fresh = make_pool();
        if (!fresh) {
          ihs::log::debug("[VulkanDrmBackend] pv pool: {}",
                          fresh.error().message());
          surface->OnScanoutRelease(db.buffer_id);
          CloseDmabufFds(&db);
          return false;
        }
        pool = fresh.value().get();
        if (!c.scene->replace_source(layer->handle(),
                                     std::move(fresh.value()))) {
          surface->OnScanoutRelease(db.buffer_id);
          CloseDmabufFds(&db);
          return false;
        }
        c.plane_plan_sig_valid = false;
      }
      SubmitPvPool(pool, db);
      surface->AckDmabufScanout(db.buffer_id);
      c.presentation.Note(surface->GetPresentationSink(), db.frame,
                          /*zero_copy=*/true);
      CloseDmabufFds(&db);
      continue;
    }

    auto pool_exp = make_pool();
    if (!pool_exp) {
      ihs::log::debug("[VulkanDrmBackend] pv pool: {}",
                      pool_exp.error().message());
      surface->OnScanoutRelease(db.buffer_id);
      CloseDmabufFds(&db);
      return false;
    }
    auto new_pool = std::move(pool_exp.value());
    auto* pool_raw = new_pool.get();
    drm::scene::LayerDesc desc{};
    desc.source = std::move(new_pool);
    desc.display.src_rect_fixed = src;
    desc.display.dst_rect = dst;
    // The producer hands over scanout-oriented (top-down) pixels, so the only
    // rotation is the layer's own.
    desc.display.rotation = place.rotation;
    desc.display.zpos = zpos;
    desc.content_type = drm::planes::ContentType::Generic;
    desc.identity_tag = tag;
    auto handle = c.scene->add_layer(std::move(desc));
    if (!handle) {
      ihs::log::debug("[VulkanDrmBackend] pv add_layer: {}",
                      handle.error().message());
      surface->OnScanoutRelease(db.buffer_id);
      CloseDmabufFds(&db);
      return false;
    }
    // Set on the layer rather than in desc: a layer marks its alpha as set
    // only through set_alpha, and one that is not marked is never written
    // back to opaque.
    if (plane_alpha != 0xFFFF) {
      if (auto* added = c.scene->find_by_identity_tag(tag); added != nullptr) {
        added->set_alpha(plane_alpha);
      }
    }
    c.plane_layer_keys.push_back(tag);
    c.plane_topology_changed = true;
    SubmitPvPool(pool_raw, db);
    surface->AckDmabufScanout(db.buffer_id);
    c.presentation.Note(surface->GetPresentationSink(), db.frame,
                        /*zero_copy=*/true);
    CloseDmabufFds(&db);
  }
  return true;
}

bool VulkanDrmBackend::ReconcilePlaneLayers(CompositorState& c,
                                            const FlutterLayer** layers,
                                            const size_t count) {
  // Only backing stores here. A platform view reaching a plane is the same
  // mechanism with a different source (a dma-buf pool fed by the producer),
  // but it is not what makes the blend expensive, so it stays on the blend
  // path and its presence is what forces this frame to bail out below.
  std::vector<const void*> present;
  present.reserve(count);
  c.pv_plan_sig = 0;

  int z_index = 0;
  for (size_t i = 0; i < count; ++i) {
    const FlutterLayer* fl = layers[i];
    if (fl == nullptr) {
      continue;
    }
    if (fl->type == kFlutterLayerContentTypePlatformView &&
        fl->platform_view != nullptr) {
      if (!ReconcilePlatformViewLayers(c, *fl, z_index, present)) {
        return false;
      }
      continue;
    }
    if (fl->type != kFlutterLayerContentTypeBackingStore ||
        fl->backing_store == nullptr) {
      return false;
    }
    const auto it = c.key_to_slot.find(fl->backing_store->user_data);
    if (it == c.key_to_slot.end()) {
      return false;
    }
    auto& [store, engine_owned, scene_source] = c.slots[it->second];
    if (store == nullptr) {
      return false;
    }
    const void* key = store.get();
    present.push_back(key);

    const drm::planes::Rect dst{static_cast<int32_t>(fl->offset.x),
                                static_cast<int32_t>(fl->offset.y),
                                static_cast<uint32_t>(fl->size.width),
                                static_cast<uint32_t>(fl->size.height)};
    // The bottom layer lands on the primary, whose zpos is immutable on some
    // drivers -- leave it unset and let the allocator place it.
    const std::optional<int> zpos =
        z_index == 0 ? std::nullopt
                     : std::optional<int>(primary_zpos_ + z_index);

    if (auto* layer = c.scene->find_by_identity_tag(const_cast<void*>(key))) {
      layer->set_dst_rect_if_changed(dst);
      layer->set_zpos_if_changed(zpos);
      ++z_index;
      continue;
    }

    if (scene_source == nullptr) {
      std::vector<drm::scene::ExternalPlaneInfo> planes;
      for (const auto& pl : store->planes()) {
        drm::scene::ExternalPlaneInfo info{};
        info.fd = store->dma_buf_fd();
        info.offset = static_cast<uint32_t>(pl.offset);
        info.pitch = static_cast<uint32_t>(pl.pitch);
        planes.push_back(info);
      }
      auto src = VkBackingStoreLayerSource::create(c.device, store->width(),
                                                   store->height(), c.fourcc,
                                                   store->modifier(), planes);
      if (!src) {
        ihs::log::debug("[VulkanDrmBackend] plane layer source: {}",
                        src.error().message());
        return false;
      }
      scene_source = std::move(src.value());
    }

    drm::scene::LayerDesc desc{};
    desc.source = std::move(scene_source);
    desc.display.dst_rect = dst;
    // Vulkan renders top-down, so no REFLECT_Y -- the GL path needs it and
    // pays for it in plane support; this path does not.
    desc.display.rotation = DRM_MODE_ROTATE_0;
    desc.display.zpos = zpos;
    desc.content_type = drm::planes::ContentType::UI;
    desc.identity_tag = const_cast<void*>(key);
    auto handle = c.scene->add_layer(std::move(desc));
    if (!handle) {
      ihs::log::debug("[VulkanDrmBackend] add_layer: {}",
                      handle.error().message());
      return false;
    }
    c.plane_layer_keys.push_back(key);
    ++z_index;
  }

  if (present.empty()) {
    return false;
  }
  // Prune layers for stores that are no longer in the frame, so the scene's
  // allocator is not holding planes for content that left.
  for (auto it = c.plane_layer_keys.begin(); it != c.plane_layer_keys.end();) {
    if (std::find(present.begin(), present.end(), *it) != present.end()) {
      ++it;
      continue;
    }
    if (auto* layer = c.scene->find_by_identity_tag(const_cast<void*>(*it))) {
      c.scene->remove_layer(layer->handle());
    }
    it = c.plane_layer_keys.erase(it);
  }
  // Every tag still in the scene is in this frame; the rest can go.
  c.pv_layer_tags.RetainOnly(present);
  return true;
}

VkImage VulkanDrmBackend::AcquireSampleScratch(CompositorState& c,
                                               const size_t slot,
                                               const uint32_t width,
                                               const uint32_t height,
                                               const VkFormat format) {
  auto& frame_scratch = c.sample_scratch[c.frame % CompositorState::kSyncRing];
  if (slot >= frame_scratch.size()) {
    frame_scratch.resize(slot + 1);
  }
  CompositorState::SampleScratch& s = frame_scratch[slot];
  if (s.image != VK_NULL_HANDLE && s.width == width && s.height == height &&
      s.format == format) {
    return s.image;  // reusable: this ring entry's last reader has retired
  }
  // Wrong size or first use. Safe to destroy without a wait for the same
  // reason the copy needs no barrier against other frames: the caller has
  // already waited this ring entry's fence.
  if (s.image != VK_NULL_HANDLE) {
    d().vkDestroyImage(device_, s.image, nullptr);
    s.image = VK_NULL_HANDLE;
  }
  if (s.memory != VK_NULL_HANDLE) {
    d().vkFreeMemory(device_, s.memory, nullptr);
    s.memory = VK_NULL_HANDLE;
  }
  s.width = width;
  s.height = height;
  s.format = format;

  VkImageCreateInfo ic{};
  ic.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  ic.imageType = VK_IMAGE_TYPE_2D;
  ic.format = format;
  ic.extent = {width, height, 1};
  ic.mipLevels = 1;
  ic.arrayLayers = 1;
  ic.samples = VK_SAMPLE_COUNT_1_BIT;
  // Plain OPTIMAL: no modifier, never scanned out, never exported. That is the
  // whole point -- it is free of the constraint that makes the store
  // unsampleable.
  ic.tiling = VK_IMAGE_TILING_OPTIMAL;
  ic.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  ic.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (d().vkCreateImage(device_, &ic, nullptr, &s.image) != VK_SUCCESS) {
    s.image = VK_NULL_HANDLE;
    return VK_NULL_HANDLE;
  }

  VkMemoryRequirements req{};
  d().vkGetImageMemoryRequirements(device_, s.image, &req);
  VkPhysicalDeviceMemoryProperties mem{};
  d().vkGetPhysicalDeviceMemoryProperties(physical_device_, &mem);
  uint32_t type = UINT32_MAX;
  for (uint32_t i = 0; i < mem.memoryTypeCount; ++i) {
    if ((req.memoryTypeBits & (1u << i)) != 0 &&
        (mem.memoryTypes[i].propertyFlags &
         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
      type = i;
      break;
    }
  }
  if (type == UINT32_MAX) {
    d().vkDestroyImage(device_, s.image, nullptr);
    s.image = VK_NULL_HANDLE;
    return VK_NULL_HANDLE;
  }
  VkMemoryAllocateInfo mai{};
  mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  mai.allocationSize = req.size;
  mai.memoryTypeIndex = type;
  if (d().vkAllocateMemory(device_, &mai, nullptr, &s.memory) != VK_SUCCESS ||
      d().vkBindImageMemory(device_, s.image, s.memory, 0) != VK_SUCCESS) {
    if (s.memory != VK_NULL_HANDLE) {
      d().vkFreeMemory(device_, s.memory, nullptr);
      s.memory = VK_NULL_HANDLE;
    }
    d().vkDestroyImage(device_, s.image, nullptr);
    s.image = VK_NULL_HANDLE;
    return VK_NULL_HANDLE;
  }
  return s.image;
}

bool VulkanDrmBackend::CompositeOverlays(VkCommandBuffer cmd,
                                         const FlutterLayer** layers,
                                         const size_t count,
                                         VkImage target_image,
                                         VkImageView target_view,
                                         const uint32_t width,
                                         const uint32_t height,
                                         const uint64_t frame,
                                         const bool draw_cursor) {
  // Cleared before the early return too: a frame that blends nothing must not
  // leave the previous frame's views looking sampled, or PublishReleaseFence
  // would hand them a fence for work that never read them.
  sampled_views_.clear();
  // The cursor drawn into the frame opens the pass on its own, on frames it
  // shows; otherwise a lone base backing store has nothing to blend over it.
  const bool cursor_shows = draw_cursor && composited_cursor_ != nullptr &&
                            composited_cursor_->Showing();
  if ((layers == nullptr || count < 2) && !cursor_shows) {
    return false;
  }
  const size_t layer_count = layers != nullptr ? count : 0;

  struct Draw {
    VkImage src;  // what is sampled: the store, or a scratch copy of it
    VkFormat format;
    int32_t dx, dy, dw, dh;
    // A Flutter store the engine renders into, to hand back as a color
    // attachment in phase 3, and the layout it is left in here. Not always
    // src: a store that cannot be sampled is copied and the copy is drawn.
    VkImage restore_image;
    VkImageLayout restore_from;
    VkSamplerYcbcrModelConversion ycbcr_model;
    VkSamplerYcbcrRange ycbcr_range;
    // A platform-view layer's crop, placement and orientation, and whether it
    // covers its rect. The defaults draw the whole image, blended.
    UvAffine uv{};
    bool opaque{false};
    // The view's opacity; 1 for backing stores.
    float alpha{1.0f};
    // The view's rounded clip; none for backing stores.
    std::optional<RoundedRect> rounded{};
    // A layer of a transformed view is drawn as this quad, not the rect.
    std::optional<wl_vulkan::LayerCompositor::Quad> quad{};
    // The view's clips that are not rects on screen, drawn as shapes.
    std::optional<ClipShapes> shapes{};
  };
  std::vector<Draw> draws;
  // Images already moved to SHADER_READ_ONLY this frame, so a buffer shown by
  // two layers is not given a second barrier from a layout it has left.
  std::vector<VkImage> transitioned;
  // A producer's own images (vk_image layers) and the layout each was handed
  // over in, to move back to after the draws: it rewrites them on this queue
  // and expects them as it left them.
  std::vector<std::pair<VkImage, VkImageLayout>> handoffs;
  draws.reserve(count);

  const auto barrier =
      [&](VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
          VkAccessFlags src_access, VkPipelineStageFlags src_stage,
          VkAccessFlags dst_access, VkPipelineStageFlags dst_stage) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = old_layout;
        b.newLayout = new_layout;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.srcAccessMask = src_access;
        b.dstAccessMask = dst_access;
        d().vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0,
                                 nullptr, 1, &b);
      };

  CompositorState& c = *compositor_;
  // Scratch copies handed out this frame; one per unsampleable store, so the
  // index is a running count rather than the layer index.
  size_t scratch_used = 0;
  // Phase 1: move every source to SHADER_READ_ONLY. Layout transitions cannot
  // happen inside a render pass, so they all precede phase 2.
  for (size_t i = 0; i < layer_count; ++i) {
    const FlutterLayer* layer = layers[i];
    if (layer == nullptr) {
      continue;
    }
    const auto dx = static_cast<int32_t>(layer->offset.x);
    const auto dy = static_cast<int32_t>(layer->offset.y);
    const auto dw = static_cast<int32_t>(layer->size.width);
    const auto dh = static_cast<int32_t>(layer->size.height);
    if (dw <= 0 || dh <= 0) {
      continue;
    }

    if (layer->type == kFlutterLayerContentTypeBackingStore &&
        layer->backing_store != nullptr) {
      const auto it = c.key_to_slot.find(layer->backing_store->user_data);
      if (it == c.key_to_slot.end()) {
        continue;
      }
      drm_kms_vulkan::VulkanBackingStore* store =
          c.slots[it->second].store.get();
      if (store == nullptr || store->image() == target_image) {
        continue;  // the base store, already resident in the target
      }
      // Only what Flutter painted: everything else in the store is
      // transparent. An overlay above a platform view is full-screen and
      // usually holds a few small widgets, and copying and blending all of it
      // cost a v3d at 1280x1440 several milliseconds a store. A store with
      // nothing painted is left out, and keeps the layout the engine left it
      // in.
      const auto store_w = static_cast<int32_t>(store->width());
      const auto store_h = static_cast<int32_t>(store->height());
      const std::optional<std::vector<RectI>> painted =
          PaintRects(*layer, store_w, store_h);
      if (painted && painted->empty()) {
        continue;
      }
      // Where the GPU refused SAMPLED, copy the store into an image that can
      // be sampled and draw that instead (#617). Reached when no modifier the
      // scanout plane accepts also supports sampling, so the store cannot be
      // made sampleable without giving up scanout.
      VkImage sampled = store->image();
      VkImageLayout leaves_store_in = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      if (!store->sampleable()) {
        VkImage scratch =
            store->copyable()
                ? AcquireSampleScratch(c, scratch_used, store->width(),
                                       store->height(), store->vk_format())
                : VK_NULL_HANDLE;
        if (scratch != VK_NULL_HANDLE) {
          ++scratch_used;
          barrier(store->image(), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                  VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
          // UNDEFINED, not the layout it was left in: every texel is about to
          // be overwritten, so discarding is both legal and cheaper.
          barrier(scratch, VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                  VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
          // The painted rects, a pixel wider so filtering at their edges reads
          // copied texels; the whole store when there is no region.
          std::vector<VkImageCopy> regions;
          const auto add_region = [&](const RectI& r) {
            VkImageCopy region{};
            region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.srcOffset = {r.x, r.y, 0};
            region.dstOffset = {r.x, r.y, 0};
            region.extent = {static_cast<uint32_t>(r.w),
                             static_cast<uint32_t>(r.h), 1};
            regions.push_back(region);
          };
          if (painted) {
            for (const RectI& r : *painted) {
              add_region(PadRect(r, 1, store_w, store_h));
            }
          } else {
            add_region({0, 0, store_w, store_h});
          }
          d().vkCmdCopyImage(
              cmd, store->image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
              scratch, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              static_cast<uint32_t>(regions.size()), regions.data());
          barrier(scratch, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_ACCESS_SHADER_READ_BIT,
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
          sampled = scratch;
          leaves_store_in = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        } else {
          // No copy available either, so the draw below samples an image whose
          // usage never permitted it. Once per process: a property of the
          // GPU's modifier sets, not of a frame.
          static std::once_flag warned_unsampleable;
          std::call_once(warned_unsampleable, [] {
            ihs::log::warn(
                "[VulkanDrmBackend] compositing an overlay layer by sampling a "
                "backing store created without SAMPLED usage, and no "
                "TRANSFER_SRC to copy it with either -- nothing this GPU "
                "scans out can be sampled (#617). Frames may be correct "
                "anyway; the usage is not");
          });
        }
      }
      if (sampled == store->image()) {
        barrier(store->image(), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
      }
      if (!painted) {
        draws.push_back({sampled, store->vk_format(), dx, dy, dw, dh,
                         store->image(), leaves_store_in,
                         VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY,
                         VK_SAMPLER_YCBCR_RANGE_ITU_NARROW});
      } else {
        // One draw per painted rect, placed where it is in the layer. The
        // first hands the store back to the engine afterwards; once is enough.
        const double sx = static_cast<double>(dw) / store_w;
        const double sy = static_cast<double>(dh) / store_h;
        bool first = true;
        for (const RectI& r : *painted) {
          const auto rx0 = static_cast<int32_t>(std::floor(r.x * sx));
          const auto ry0 = static_cast<int32_t>(std::floor(r.y * sy));
          const auto rx1 = static_cast<int32_t>(std::ceil((r.x + r.w) * sx));
          const auto ry1 = static_cast<int32_t>(std::ceil((r.y + r.h) * sy));
          Draw dr{sampled,
                  store->vk_format(),
                  dx + rx0,
                  dy + ry0,
                  rx1 - rx0,
                  ry1 - ry0,
                  first ? store->image() : VK_NULL_HANDLE,
                  leaves_store_in,
                  VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY,
                  VK_SAMPLER_YCBCR_RANGE_ITU_NARROW};
          dr.uv = UvForRect(r, store_w, store_h);
          draws.push_back(dr);
          first = false;
        }
      }
    } else if (layer->type == kFlutterLayerContentTypePlatformView &&
               layer->platform_view != nullptr) {
      std::shared_ptr<ICompositorSurface> surface;
      {
        const std::lock_guard<std::mutex> lock(compositor_surfaces_mu_);
        if (const auto it =
                compositor_surfaces_.find(layer->platform_view->identifier);
            it != compositor_surfaces_.end()) {
          surface = it->second;
        }
      }
      if (!surface) {
        continue;
      }
      // Every layer of the view, bottom to top, each cropped, placed within
      // the view and oriented as the producer asked (ihs_pv_submit_layers);
      // a plain producer is one layer drawn whole.
      const RectI view{dx, dy, dw, dh};
      // Each layer is cropped to the view's clip, its corners cut to the
      // rounded clip, and drawn at the view's opacity. A view under a
      // rotation, skew, mirror or perspective is drawn through its transform,
      // its clips tested against where it really is.
      const std::optional<ihs::platform_view::TransformedView> transformed =
          ihs::platform_view::TransformedViewOf(*layer, PresentPixelRatio());
      const std::optional<RectI> clip =
          transformed ? transformed->clip
                      : ihs::platform_view::ClipRectOf(*layer);
      const std::optional<RoundedRect> rounded =
          transformed ? transformed->rounded
                      : ihs::platform_view::RoundedClipOf(*layer);
      const std::optional<ClipShapes> shapes =
          ihs::platform_view::ClipShapesOf(*layer);
      const float alpha = ihs::platform_view::OpacityOf(*layer);
      bool sampled = false;
      for (size_t li = 0, n = surface->GetLayerCount(); li < n; ++li) {
        const auto img = surface->GetLayerVulkanImage(li);
        if (img.image == nullptr || img.width <= 0 || img.height <= 0) {
          continue;  // no Vulkan image yet, or a GL-only producer
        }
        const auto& g = img.geometry;
        LayerPlacement place;
        std::optional<wl_vulkan::LayerCompositor::Quad> quad;
        if (transformed) {
          QuadPlacement q;
          if (!PlaceLayerThrough(g.src, g.dst, g.transform, g.opaque,
                                 static_cast<uint32_t>(img.width),
                                 static_cast<uint32_t>(img.height),
                                 transformed->width, transformed->height,
                                 transformed->map, &q,
                                 clip ? &*clip : nullptr)) {
            continue;  // entirely outside its clip
          }
          quad = wl_vulkan::LayerCompositor::Quad{
              q.origin, q.edge_s, q.edge_t, q.w0, q.ws, q.wt, q.bounds, q.grow};
          place.dst = q.bounds;
          place.uv = q.uv;
          place.opaque = q.opaque;
        } else if (!PlaceLayer(g.src, g.dst, g.transform, g.opaque,
                               static_cast<uint32_t>(img.width),
                               static_cast<uint32_t>(img.height), view, &place,
                               clip ? &*clip : nullptr)) {
          continue;  // entirely outside the view or its clip
        }
        if (!img.top_first) {
          place.uv = FlipRows(place.uv);
        }
        auto src = reinterpret_cast<VkImage>(img.image);
        // Wait the producer's work before sampling. An implicit-sync producer
        // stalls before submitting and hands back -1, which is why this path
        // went unexercised; an explicit-sync one hands over a sync_file, and
        // without this the blend samples a buffer the producer may still be
        // writing.
        CollectAcquireWait(c, surface.get(), li);
        // 0 keeps the historical B8G8R8A8_UNORM contract for RGB producers; a
        // planar producer reports its own format plus the conversion
        // parameters.
        const VkFormat src_format = img.format != 0
                                        ? static_cast<VkFormat>(img.format)
                                        : VK_FORMAT_B8G8R8A8_UNORM;
        const bool seen = std::find(transitioned.begin(), transitioned.end(),
                                    src) != transitioned.end();
        if (img.handoff_layout != 0) {
          // Rewritten by the producer on this queue every frame, in whatever
          // layout it handed over: depend on all prior work on the queue,
          // which its render is part of.
          if (!seen) {
            const auto from = static_cast<VkImageLayout>(img.handoff_layout);
            barrier(src, from, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_ACCESS_MEMORY_WRITE_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            transitioned.push_back(src);
            handoffs.emplace_back(src, from);
          }
        } else if (const auto cur = static_cast<VkImageLayout>(
                       surface->GetLayerVulkanImageLayout(li));
                   cur != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && !seen) {
          const bool from_preinit = cur == VK_IMAGE_LAYOUT_PREINITIALIZED;
          barrier(src, cur, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  from_preinit ? VK_ACCESS_HOST_WRITE_BIT : 0,
                  from_preinit ? VK_PIPELINE_STAGE_HOST_BIT
                               : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  VK_ACCESS_SHADER_READ_BIT,
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
          transitioned.push_back(src);
        }
        if (img.handoff_layout == 0) {
          surface->SetLayerVulkanImageLayout(
              li, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        draws.push_back(
            {src, src_format, place.dst.x, place.dst.y, place.dst.w,
             place.dst.h, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED,
             static_cast<VkSamplerYcbcrModelConversion>(img.ycbcr_model),
             static_cast<VkSamplerYcbcrRange>(img.ycbcr_range), place.uv,
             place.opaque, alpha, rounded, quad, shapes});
        compositor_->presentation.Note(surface->GetPresentationSink(),
                                       img.frame, /*zero_copy=*/false);
        sampled = true;
      }
      if (!sampled) {
        continue;
      }
      // This frame's submit reads the view's image, so its completion is what
      // frees the producer's ring slot. Keep the surface alive until that
      // fence has been handed over (the map entry can be erased meanwhile).
      sampled_views_.push_back(std::move(surface));
    }
  }

  if (draws.empty() && !cursor_shows) {
    return false;
  }
  // Back to the layout each producer handed its image over in, once the draws
  // that read it are done. On every way out past phase 1.
  const auto restore_handoffs = [&] {
    for (const auto& [image, layout] : handoffs) {
      barrier(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, layout,
              VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
              0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    }
  };

  // Built here rather than at init: the pipeline is keyed to the slot format,
  // and a failure must not be retried every frame.
  if (!layer_compositor_ && !layer_compositor_failed_) {
    std::string err;
    layer_compositor_ = wl_vulkan::LayerCompositor::Create(
        device_, VK_FORMAT_B8G8R8A8_UNORM, err,
        wl_vulkan::LayerCompositor::ContentMode::kPreserve, physical_device_);
    if (!layer_compositor_) {
      layer_compositor_failed_ = true;
      ihs::log::error(
          "[VulkanDrmBackend] platform-view blend unavailable ({}); views will "
          "not composite",
          err);
    }
  }
  if (!layer_compositor_) {
    restore_handoffs();
    return false;
  }

  // The cursor's sprite, uploaded when it changed: a transfer, so before the
  // pass opens.
  const bool cursor = cursor_shows && composited_cursor_->Prepare(cmd, frame);

  // Phase 2: one render pass, layers blended in z-order over the base, the
  // cursor last.
  bool opened = false;
  if (layer_compositor_->BeginFrame(cmd, target_view, width, height, frame)) {
    opened = true;
    for (const Draw& dr : draws) {
      layer_compositor_->DrawLayer(
          cmd, dr.src, dr.format, dr.ycbcr_model, dr.ycbcr_range, dr.dx, dr.dy,
          dr.dw, dr.dh, dr.uv, dr.opaque, dr.alpha,
          dr.rounded ? &*dr.rounded : nullptr, dr.quad ? &*dr.quad : nullptr,
          dr.shapes ? &*dr.shapes : nullptr);
    }
    if (cursor) {
      composited_cursor_->Draw(*layer_compositor_, cmd);
    }
    wl_vulkan::LayerCompositor::EndFrame(cmd);
  }

  // Phase 3: hand the Flutter stores back as color attachments for the engine's
  // next render. Runs even if the pass never opened, since phase 1 moved them.
  for (const Draw& dr : draws) {
    if (dr.restore_image == VK_NULL_HANDLE) {
      continue;
    }
    // A copied store was left in TRANSFER_SRC by the copy, not read by the
    // draw; anything else was sampled directly. Restoring from the wrong
    // layout would discard the engine's contents.
    const bool copied = dr.restore_from == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier(dr.restore_image, dr.restore_from,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            copied ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_SHADER_READ_BIT,
            copied ? VK_PIPELINE_STAGE_TRANSFER_BIT
                   : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
  }
  restore_handoffs();
  return opened;
}

bool VulkanDrmBackend::RecordTurn(CompositorState& c,
                                  VkCommandBuffer cmd,
                                  VkImage image) {
  drm_kms_vulkan::VulkanBackingStore* store = nullptr;
  for (const auto& slot : c.slots) {
    if (slot.store && slot.store->image() == image) {
      store = slot.store.get();
      break;
    }
  }
  if (store == nullptr || !c.turn || c.turn_target >= c.turn_targets.size()) {
    return false;
  }
  if (!turn_compositor_ && !turn_compositor_failed_) {
    std::string err;
    turn_compositor_ = wl_vulkan::LayerCompositor::Create(
        device_, VK_FORMAT_B8G8R8A8_UNORM, err,
        wl_vulkan::LayerCompositor::ContentMode::kClear);
    if (!turn_compositor_) {
      turn_compositor_failed_ = true;
      ihs::log::error(
          "[VulkanDrmBackend] --drm-rotation cannot be turned on the GPU ({}); "
          "the display will show the last turned frame",
          err);
    }
  }
  if (!turn_compositor_) {
    return false;
  }

  const auto barrier =
      [cmd](VkImage img, VkImageLayout from, VkImageLayout to,
            VkAccessFlags src_access, VkPipelineStageFlags src_stage,
            VkAccessFlags dst_access, VkPipelineStageFlags dst_stage) {
        const VkImageMemoryBarrier b =
            ColorBarrier(img, from, to, src_access, dst_access);
        d().vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0,
                                 nullptr, 1, &b);
      };

  // The slot was last written by the engine, the overlay blend or the HUD, and
  // may have been through a barrier to GENERAL since: wait on all of it.
  constexpr VkPipelineStageFlags kAfterEverything =
      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
  constexpr VkAccessFlags kWrites =
      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

  // Sample the slot itself where its usage allows; otherwise a copy of it
  // (#617). A slot made from render_modifiers is normally sampleable, which
  // is why it is made that way.
  VkImage sampled = image;
  VkImageLayout left_in = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  if (!store->sampleable()) {
    // Past every index an overlay blend can take (at most one per slot).
    VkImage scratch =
        store->copyable()
            ? AcquireSampleScratch(c, CompositorState::kMaxRing, store->width(),
                                   store->height(), store->vk_format())
            : VK_NULL_HANDLE;
    if (scratch != VK_NULL_HANDLE) {
      barrier(image, VK_IMAGE_LAYOUT_GENERAL,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kWrites, kAfterEverything,
              VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      barrier(scratch, VK_IMAGE_LAYOUT_UNDEFINED,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_TRANSFER_BIT);
      VkImageCopy region{};
      region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.extent = {store->width(), store->height(), 1};
      d().vkCmdCopyImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         scratch, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                         &region);
      barrier(scratch, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
              VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
      sampled = scratch;
      left_in = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    } else {
      static std::once_flag warned;
      std::call_once(warned, [] {
        ihs::log::warn(
            "[VulkanDrmBackend] turning --drm-rotation by sampling a render "
            "buffer created without SAMPLED usage, and no TRANSFER_SRC to "
            "copy it with either (#617). Frames may be correct anyway; the "
            "usage is not");
      });
    }
  }
  if (sampled == image) {
    barrier(image, VK_IMAGE_LAYOUT_GENERAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kWrites, kAfterEverything,
            VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
  }

  // The whole frame, turned onto the panel: one opaque quad. Vulkan images
  // are first row first, so the frame's own mapping is the identity.
  const DisplayRotation& turn = *c.turn;
  const auto& target = c.turn_targets[c.turn_target];
  bool drawn = false;
  if (turn_compositor_->BeginFrame(cmd, target->view(), target->width(),
                                   target->height(), c.frame)) {
    const RectI dst = turn.ToPanel(RectI{0, 0, turn.render_w, turn.render_h});
    turn_compositor_->DrawLayer(cmd, sampled, store->vk_format(),
                                VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY,
                                VK_SAMPLER_YCBCR_RANGE_ITU_NARROW, dst.x, dst.y,
                                dst.w, dst.h, turn.ToPanel(UvAffine{}),
                                /*opaque=*/true);
    wl_vulkan::LayerCompositor::EndFrame(cmd);
    drawn = true;
    // The pass leaves the target in GENERAL; make its writes visible to the
    // scanout engine, as the slot's own barrier does on the unturned path.
    barrier(target->image(), VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_MEMORY_READ_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  }

  // Back to GENERAL, where every present leaves a slot.
  const bool copied = left_in == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  barrier(image, left_in, VK_IMAGE_LAYOUT_GENERAL,
          copied ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_SHADER_READ_BIT,
          copied ? VK_PIPELINE_STAGE_TRANSFER_BIT
                 : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
          0, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  return drawn;
}
#endif  // BUILD_COMPOSITOR

bool VulkanDrmBackend::PresentLayersImpl(const FlutterLayer** layers,
                                         size_t count) {
  const std::lock_guard<std::mutex> frame_lock(frame_mu_);
  // A layer here is the evidence that the engine could build a render target
  // from the backing store this backend handed it. An engine that could not
  // still presents -- with no layers at all -- so the test is what arrived,
  // not that present was called. See ReportIfEngineNeverPresents.
  if (count > 0) {
    layers_presented_ = true;
  }
  if (!compositor_ && unplugged_.load(std::memory_order_acquire)) {
    return true;  // its card is given up
  }
  if (!compositor_ || !compositor_->scene) {
    return false;
  }
  // Drawn while its card was given up: ack it unshown, the next one is drawn
  // into a buffer the card has.
  for (size_t i = 0; i < count; ++i) {
    if (layers[i]->type == kFlutterLayerContentTypeBackingStore &&
        IsOffscreen(layers[i]->backing_store->user_data)) {
      return true;
    }
  }
  // Notes a previous present left without committing were for a frame that
  // never reached the display.
  compositor_->presentation.Discard();
  // An output that is parked, or whose connector is gone: nothing to show it
  // on. The frame's store goes back with the engine's collect, unscanned
  // (#1009).
  if (unplugged_.load(std::memory_order_acquire)) {
    HoldParkedFrame();
    return true;
  }
  // Another resolution is latched and this frame was drawn before the engine
  // heard of it. The next one brings it in (AcquireScanoutSlot).
  if (PendingExtentMode()) {
    return true;
  }
  // Lease revoked: the leased KMS objects are gone from this fd's view, so
  // every atomic commit naming them fails -- and a failed commit produces no
  // PAGE_FLIP_EVENT, so the flip path would churn rather than settle. Park the
  // vsync source instead: SubmitBaton parks the baton, no OnVsync fires, and
  // raster stalls, which is the same steady state the libseat pause path
  // produces for the gated state. Returning true
  // reports the frame as presented -- it was not, but the alternative is the
  // engine treating a revoked lease as a render error. Reacquire unparks by
  // reacquiring; until then the exit policy is the way out.
  if (lease_revoked_ && lease_revoked_()) {
    vsync_.SetSourcePending(true);
    if (!lease_revoked_logged_.exchange(true, std::memory_order_relaxed)) {
      ihs::log::warn(
          "[VulkanDrmBackend] lease revoked — gating commits and parking "
          "vsync; the panel stops updating until the lease is reacquired");
    }
    return true;
  }
  CompositorState& c = *compositor_;
  PublishLatchLead();  // the window may have moved since the last present
#if BUILD_COMPOSITOR
  ApplyPlaneClaims(c);
  // Before anything records: no frame of this present binds what is freed.
  ReapDeferredDestroys();
#endif
  static const bool stage_profile_enabled =
      profiling::FrameProfile::Enabled("IVI_DRMVK_PROFILE");
  const uint64_t t0 = stage_profile_enabled ? MonotonicNs() : 0;
  const FlutterLayer* bs_layer = nullptr;
  for (size_t i = 0; i < count; ++i) {
    if (layers[i]->type == kFlutterLayerContentTypeBackingStore) {
      bs_layer = layers[i];
      break;
    }
  }
  if (bs_layer == nullptr) {
    return false;
  }
  // Try to give every layer its own plane first. Falling through costs a
  // reconcile and a TEST_ONLY commit, which is why the rejection latches a log
  // line rather than being silent -- a frame shape that never places is worth
  // knowing about.
#if BUILD_COMPOSITOR
  // A frame the composited cursor shows on takes the blend below: the plane
  // path scans the stores out as they are, with nowhere to draw it.
  const bool cursor_shows =
      composited_cursor_ != nullptr && composited_cursor_->Showing();
  if (plane_layers_ && !plane_layers_latched_off_ && !cursor_shows &&
      PresentLayersViaPlanes(layers, count)) {
    return true;
  }
#endif
  // The plane attempt, if any, did not commit: what it noted is not going to
  // be shown that way.
  c.presentation.Discard();
  const auto it = c.key_to_slot.find(bs_layer->backing_store->user_data);
  if (it == c.key_to_slot.end()) {
    return false;
  }
  return PresentSlot(it->second, layers, count, t0);
}

// The present sequence, shared by the two ways a frame arrives: the compositor
// path (present_layers, with a layer stack to composite) and the root-surface
// path (present_image, one image and no layers). Everything from the scanout
// barrier onward is identical; only how the slot was chosen differs.
#if BUILD_COMPOSITOR
// The plane path consumes the engine's layer list, which only exists on the
// compositor callbacks; its declarations are guarded, so these are too.
void VulkanDrmBackend::DrainDeferredScanoutReleases(CompositorState& c) {
  // Take the batch under the lock and fire the callbacks without it: they run
  // producer code (an eventfd signal) and must not re-enter under our mutex.
  std::vector<CompositorState::DeferredRelease> batch;
  {
    const std::scoped_lock lock(c.deferred_releases_mu);
    batch.swap(c.deferred_releases);
  }
  for (auto& r : batch) {
    if (!r.surface) {
      continue;
    }
    // Publish the fence before the release, so a producer woken by the
    // release already has something to wait on rather than racing to read a
    // field about to be written. dup, not fd(): SetReleaseFenceFd takes
    // ownership while SyncFence closes its own when the batch goes out of
    // scope, and handing fd() over directly would double-close.
    if (r.fence.valid()) {
      if (const int fd = ::dup(r.fence.fd()); fd >= 0) {
        r.surface->SetReleaseFenceFd(fd);
      }
    }
    r.surface->OnScanoutKeyRelease(r.key);
  }
}

bool VulkanDrmBackend::PresentLayersViaPlanes(const FlutterLayer** layers,
                                              const size_t count) {
  CompositorState& c = *compositor_;
  // Buffers displaced by the previous present. drm-cxx releases at
  // displacement, not at flip, so this is deliberately one present late: the
  // flip that retired them is the one waited on just below.
  DrainDeferredScanoutReleases(c);

  // Whether this frame can go on planes at all, decided before any frame is
  // taken from a producer or any layer is built: one with more layers than the
  // CRTC has planes cannot, and neither, for a while, can one shaped like a
  // frame the allocator just turned down. Rejected layers are torn down, so
  // asking again would rebuild every pool and import every buffer first.
  const auto [needed_planes, frame_shape] = FramePlaneDemand(layers, count);
  const size_t plane_budget = PlaneBudget();
  if (needed_planes > plane_budget) {
    if (!plane_budget_exceeded_) {
      plane_budget_exceeded_ = true;
      ihs::log::info(
          "[VulkanDrmBackend] {} layers for {} planes; blending (said once "
          "until a frame fits)",
          needed_planes, plane_budget);
    }
    DropPlaneLayers(c);
    return false;
  }
  plane_budget_exceeded_ = false;
  if (!plane_backoff_.ShouldTry(frame_shape)) {
    return false;
  }

  if (!ReconcilePlaneLayers(c, layers, count)) {
    DropPlaneLayers(c);
    return false;
  }

  // Ask before recording. A layer the allocator cannot place comes back
  // Composited -- drm-cxx's CPU canvas, far slower than the blend we already
  // have -- or Unassigned, which drops it. Either way the frame goes back to
  // the blend, and that has to be decided now: the command buffer below is
  // recorded on the assumption that nothing needs compositing.
  //
  // All-or-nothing, not per layer. A layer blended into the bottom store sits
  // below anything on an overlay plane, so mixing the two inverts the stack
  // wherever a blended layer belongs above a placed one.
  // Steady state re-asks a question whose inputs have not changed. The
  // allocator is deterministic for a given layer set, so cache the verdict
  // against a signature of it and skip the ioctl while that holds; a topology
  // change or any geometry move invalidates it.
  size_t sig = MixShape(c.plane_layer_keys.size(), c.pv_plan_sig);
  for (const void* k : c.plane_layer_keys) {
    sig = MixShape(sig, reinterpret_cast<uintptr_t>(k));
  }
  sig = MixShape(sig, frame_shape);
  if (!c.plane_topology_changed && c.plane_plan_sig_valid &&
      c.plane_plan_sig == sig) {
    return CommitPlaneFrame(c, layers, count, /*assigned=*/0);
  }

  auto test = c.scene->test();
  if (!test) {
    if (test.error() != std::errc::permission_denied) {
      DropPlaneLayers(c);
      plane_backoff_.Rejected(frame_shape);
    }
    return false;
  }
  for (const auto& p : test->placements) {
    if (p.placement != drm::scene::LayerPlacement::AssignedToPlane) {
      if (!plane_test_rejected_) {
        plane_test_rejected_ = true;
        ihs::log::info(
            "[VulkanDrmBackend] {} of {} layers would not get a plane; "
            "blending instead (said once)",
            test->layers_total - test->layers_assigned, test->layers_total);
      }
      DropPlaneLayers(c);
      plane_backoff_.Rejected(frame_shape);
      return false;
    }
  }

  plane_backoff_.Accepted();
  c.plane_plan_sig = sig;
  c.plane_plan_sig_valid = true;
  return CommitPlaneFrame(c, layers, count, test->layers_assigned);
}

bool VulkanDrmBackend::CommitPlaneFrame(CompositorState& c,
                                        const FlutterLayer** layers,
                                        const size_t count,
                                        const size_t assigned) {
  const auto drawn = c.TakeDrawTime();
  // Every store is scanned out and none is sampled, so the barrier only makes
  // the engine's writes visible: no blend, no copy.
  std::vector<VkImage> images;
  std::vector<size_t> slots;
  images.reserve(count);
  slots.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    if (layers[i] == nullptr ||
        layers[i]->type != kFlutterLayerContentTypeBackingStore ||
        layers[i]->backing_store == nullptr) {
      continue;
    }
    const auto it = c.key_to_slot.find(layers[i]->backing_store->user_data);
    if (it == c.key_to_slot.end()) {
      continue;
    }
    if (auto* store = c.slots[it->second].store.get(); store != nullptr) {
      images.push_back(store->image());
      slots.push_back(it->second);
    }
  }
  const ScopedFd scanout_fence(SubmitScanoutBarrier(
      c, VK_NULL_HANDLE, VK_NULL_HANDLE, 0, 0, layers, count, &images));

  // Same single-flip pacing as the blend path: one flip in flight whatever the
  // plane count.
  (void)c.AwaitFlip();
  CatchUp(c);
  // No flip is in flight now, which is when a latched mode change can go in.
  if (mode_change_pending_.load(std::memory_order_acquire)) {
    ApplyPendingModeChange();
  }
  // That flip completed, so the slots it carried are the ones now scanning and
  // whatever they displaced is free to be handed out again.
  if (!c.plane_pending_slots.empty()) {
    c.plane_scanning_slots = std::move(c.plane_pending_slots);
    c.plane_pending_slots.clear();
  }

  // Hand the render-done fence to each store's source so KMS waits on the GPU
  // rather than the raster thread. import_fd dups; ours is ScopedFd's.
  if (scanout_fence.get() >= 0) {
    for (const size_t slot : slots) {
      const auto* store = c.slots[slot].store.get();
      auto* layer = c.scene->find_by_identity_tag(
          const_cast<void*>(static_cast<const void*>(store)));
      if (layer == nullptr) {
        continue;
      }
      if (auto* src =
              dynamic_cast<VkBackingStoreLayerSource*>(&layer->source())) {
        if (auto f = drm::sync::SyncFence::import_fd(scanout_fence.get())) {
          src->set_acquire_fence(std::move(f.value()));
        }
      }
    }
  }

  // A plane entering or leaving needs ALLOW_MODESET, which cannot be
  // non-blocking; steady state is a non-blocking flip we pace against.
  const bool modeset = c.first_commit || c.plane_topology_changed;
  const uint32_t flags =
      modeset ? 0U : (DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK);
  // Before the latch below: the vsync provider reads both.
  c.SetFlipFence(scanout_fence.get());
  // Arm before the ioctl: the flip reader can dispatch this commit's event
  // before we return, and a latch raised afterwards parks the next baton for
  // good (#649). Mirrors into SetSourcePending, which is this backend's gate.
  ScopedFlipArm arm(c.flip_pending, vsync_, !modeset, /*drives_vsync=*/true,
                    /*mirror_source_pending=*/true);
  // Staged before the ioctl for the same reason as the latch: the flip event
  // reads c.presentation_serial to name what it showed.
  ScopedPresentation pres(c, modeset);
  // The plane path waits for no window: its flips are not judged.
  c.commit_target_ns.store(0, std::memory_order_release);
  auto report = c.scene->commit(flags, this);
  if (!report) {
    // A new resolution is not given up on yet: the blend path tries it next.
    if (!ExtentUnconfirmed()) {
      SettleModeChange(false, IsMasterRevoked(report.error()));
    }
    // Same EACCES reasoning as the ring path below.
    if (IsMasterRevoked(report.error())) {
      if (!session_paused_.load(std::memory_order_acquire)) {
        ihs::log::warn(
            "[VulkanDrmBackend] plane commit: master revoked ({}); skip frame",
            report.error().message());
      }
    } else {
      ihs::log::error("[VulkanDrmBackend] plane commit: {} (errno {})",
                      report.error().message(), report.error().value());
    }
    DropPlaneLayers(c);
    plane_layers_latched_off_ = true;
    PublishLatchLead();
    ihs::log::warn(
        "[VulkanDrmBackend] plane layers off for this session after a commit "
        "failure; blending from here");
    pres.Abort();
    return false;
  }
  // Say so once, positively. Everything else about this path is visible only
  // as an absence -- no rejection, no fallback warning -- and an absence is
  // not evidence that it ran.
  if (assigned != 0 && plane_layers_confirmed_ != assigned) {
    plane_layers_confirmed_ = assigned;
    ihs::log::info(
        "[VulkanDrmBackend] presenting on KMS planes: {} layers, no blend",
        assigned);
  }
  NoteArmedPlanes(*report);
  c.plane_topology_changed = false;
  SettleModeChange(true, false);
#if defined(UNIT_TEST)
  // The commit is in flight; on the pre-fix ordering the serial still names the
  // previous frame at this point, which is exactly what the flip event would
  // read. A test observes it here.
  if (on_commit_returned_) {
    on_commit_returned_();
  }
#endif
  pres.Commit();
  if (modeset) {
    // Blocking modeset: no flip event, so these slots are already scanning.
    c.NoteModeset();
    c.plane_scanning_slots = slots;
  } else {
    c.plane_pending_slots = slots;
    c.committed = drawn;
    arm.Commit();
  }

  // Report each view's plane back, for ihs_pv_grant_drm_plane_id.
  {
    const std::lock_guard<std::mutex> lock(compositor_surfaces_mu_);
    for (auto& [id, surface] : compositor_surfaces_) {
      if (!surface) {
        continue;
      }
      if (auto* layer = c.scene->find_by_identity_tag(
              const_cast<void*>(static_cast<const void*>(surface.get())))) {
        surface->SetScanoutPlane(layer->last_assigned_plane_id().value_or(0));
      }
    }
  }
  ++c.frame;
  return true;
}

#endif  // BUILD_COMPOSITOR

void VulkanDrmBackend::CatchUp(CompositorState& c) {
  const auto drawn = std::exchange(c.committed, {});
  // The primary's flips alone are Flutter's clock.
  if (primary_ != nullptr || drawn.start_ns == 0) {
    return;
  }
  const uint64_t done = c.DrawnNs(drawn.end_ns);
  if (c.catch_up.OnFrame(
          drawn.behind,
          done != 0 ? std::max(done, drawn.end_ns) - drawn.start_ns : 0,
          c.period_ns)) {
    vsync_.SkipNextVblank();
    c.caught_up.fetch_add(1, std::memory_order_relaxed);
  }
}

bool VulkanDrmBackend::LatchesPlatformViews(const FlutterLayer** layers,
                                            const size_t count) {
  for (size_t i = 0; i < count; ++i) {
    if (layers[i] != nullptr &&
        layers[i]->type == kFlutterLayerContentTypePlatformView) {
      return true;
    }
  }
  return false;
}

bool VulkanDrmBackend::PresentSlot(const size_t slot,
                                   const FlutterLayer** layers,
                                   const size_t count,
                                   const uint64_t t0) {
  CompositorState& c = *compositor_;
  static const bool stage_profile_enabled =
      profiling::FrameProfile::Enabled("IVI_DRMVK_PROFILE");
  drm_kms_vulkan::VulkanBackingStore* store = c.slots[slot].store.get();
  auto drawn = c.TakeDrawTime();
  // Flush the renderer's color writes so the scanout engine sees this frame.
  // The embedder host-syncs all layers before present_layers, so the render is
  // already retired; this barrier only makes the writes visible to KMS. On the
  // explicit-sync path it returns a sync_file the scene hands to IN_FENCE_FD so
  // the kernel — not the raster thread — waits on it; -1 means CPU-fenced.
  // Platform views composite here, from the newest buffer each producer has
  // submitted.
  ScopedFd scanout_fence;
  uint64_t composite_start = 0;
  uint64_t composite_end = 0;
  const auto submit = [&] {
    composite_start = MonotonicNs();
    scanout_fence.reset(SubmitScanoutBarrier(c, store->image(), store->view(),
                                             store->width(), store->height(),
                                             layers, count));
    composite_end = MonotonicNs();
  };
  // Before the wait for the flip ahead, where nothing in it is better taken
  // later: the GPU is done sooner, and its fence says how long the frame took
  // and not how long it waited (CatchUp). A turned frame needs that flip to
  // free its target.
#if BUILD_COMPOSITOR
  const bool draws_cursor =
      composited_cursor_ != nullptr && composited_cursor_->Showing();
#else
  constexpr bool draws_cursor = false;
#endif
  const bool early = !c.first_commit && !c.turn && !draws_cursor &&
                     !LatchesPlatformViews(layers, count) &&
                     !mode_change_pending_.load(std::memory_order_acquire);
  if (early) {
    submit();
    drawn.end_ns = composite_end;
  }

  // The engine's raster thread pipelines: it hands us frame N+1 while flip N is
  // still in flight, and a single plane can hold only one flip, so we wait for
  // the previous flip here. Do NOT read the fd — the async reader is the single
  // reader (a second drmHandleEvent would race it); poll the flag instead.
  // A short wait (~1 vblank slice) is the normal cost of single-plane double
  // buffering; only a wait past the refresh period is a real stall (a dropped
  // flip event or buffer starvation), which the counter flags.
  const uint32_t spin_ms = c.AwaitFlip();
  CatchUp(c);
  // No flip is in flight now, which is when a latched mode change can go in.
  if (mode_change_pending_.load(std::memory_order_acquire)) {
    ApplyPendingModeChange();
  }
  const bool stalled = uint64_t{spin_ms} * 1'000'000U > c.period_ns;
  // Rotate: the completed flip's slot is now scanning; the slot it replaced
  // returns to the free pool. Raster-thread-local (the reader never touches
  // it).
  if (c.pending_slot >= 0) {
    c.scanning_slot = c.pending_slot;
    c.pending_slot = -1;
  }
  // The same for the turn targets, when the GPU turns the frame: pick one KMS
  // is neither scanning nor about to, for the barrier below to draw into.
  if (c.turn) {
    if (c.turn_pending >= 0) {
      c.turn_scanning = c.turn_pending;
      c.turn_pending = -1;
    }
    for (size_t k = 0; k < c.turn_targets.size(); ++k) {
      const size_t cand = (c.turn_target + 1 + k) % c.turn_targets.size();
      if (static_cast<int>(cand) != c.turn_scanning &&
          static_cast<int>(cand) != c.turn_pending) {
        c.turn_target = cand;
        break;
      }
    }
  }
  // Then hold the composite until the repaint window opens, so a producer
  // buffer that lands meanwhile makes this vblank rather than the next. The
  // flip lands on the same vblank either way. Only a frame with a platform
  // view in it waits (#983): the wait is on Flutter's raster thread, and a
  // frame with nothing to latch late only costs Flutter its next frame.
  // The vblank this present is judged against, recorded here so a composite
  // that overruns it counts as a miss; 0 for one that arrived after its window
  // opened, which a wider window would not have helped.
  uint64_t judged_target = 0;
  // The last composite has retired by now -- its flip has landed -- so its
  // fence says how long it took. The window must leave that much room.
  if (c.composite_fence >= 0) {
    const uint64_t done = SyncFileSignaledNs(c.composite_fence);
    if (done > c.composite_submit_ns) {
      c.composite_ns =
          TrackCompositeNs(c.composite_ns, done - c.composite_submit_ns);
    }
    ::close(c.composite_fence);
    c.composite_fence = -1;
  }
  const uint64_t window = EffectiveRepaintWindowNs(
      c.repaint_window_ns.load(std::memory_order_relaxed), c.composite_ns,
      c.period_ns);
  c.effective_window_ns.store(window, std::memory_order_relaxed);
  c.last_hold_ns = 0;
  if (!c.first_commit && LatchesPlatformViews(layers, count)) {
    const uint64_t arrival = MonotonicNs();
    const uint64_t last_flip = c.last_flip_ns.load(std::memory_order_acquire);
    const uint64_t delay =
        RepaintDelayNs(arrival, last_flip, c.period_ns, window);
    c.last_hold_ns = delay;
    if (delay > 0) {
      std::this_thread::sleep_for(std::chrono::nanoseconds(delay));
    }
    judged_target = JudgedTargetNs(arrival, last_flip, c.period_ns, window);
  }
  const uint64_t t1 = stage_profile_enabled ? MonotonicNs() : 0;

  // Owned here so every exit below closes it exactly once --- the early returns
  // during layer creation included.
  if (!early) {
    submit();
  }
  const uint64_t t2 = stage_profile_enabled ? MonotonicNs() : 0;
  // Measure the composite: on the CPU-fence path it has retired by now, and
  // on the explicit-sync path a copy of its fence is read by the next present.
  if (scanout_fence.get() >= 0) {
    c.composite_fence = ::fcntl(scanout_fence.get(), F_DUPFD_CLOEXEC, 0);
    c.composite_submit_ns = composite_start;
  } else {
    c.composite_ns =
        TrackCompositeNs(c.composite_ns, composite_end - composite_start);
  }

  // Create the single presenting layer once the ring has a slot; thereafter the
  // ring source rotates which slot's framebuffer the layer scans out.
  if (!c.layer) {
    if (c.ring == nullptr) {
      return false;
    }
    drm::scene::LayerDesc desc;
    desc.source = std::move(c.ring_owner);
    // dst_rect is the CRTC mode; src_rect defaults to the buffer's full extent
    // (the render size). For a 90/270 rotation the render buffer is landscape
    // and the plane rotates it onto the portrait CRTC, so dst != src extent.
    // Turned on the GPU, the buffer is a panel-sized turn target and the
    // rotation ROTATE_0.
    desc.display.dst_rect = {0, 0, c.crtc_width, c.crtc_height};
    desc.display.rotation = c.rotation;
    auto layer = c.scene->add_layer(std::move(desc));
    if (!layer) {
      ihs::log::error("[VulkanDrmBackend] add_layer: {}",
                      layer.error().message());
      return false;
    }
    c.layer = layer.value();
  }

  // Mark the slot ready. On the explicit-sync path, hand its render-done
  // sync_file to the source as the acquire fence (the scene lowers it to the
  // plane's IN_FENCE_FD). import_fd dups, so the fence the ring receives is its
  // own; ours is closed by ScopedFd on the way out either way. Turned on the
  // GPU, the ring's slots are the turn targets and the one drawn is ready.
  const size_t ready = c.turn ? c.turn_target : slot;
  if (scanout_fence.get() >= 0) {
    if (auto fence = drm::sync::SyncFence::import_fd(scanout_fence.get())) {
      c.ring->SetReady(ready, std::move(fence.value()));
    } else {
      c.ring->SetReady(ready);
    }
  } else {
    c.ring->SetReady(ready);
  }
  // First commit is a blocking modeset (the scene adds ALLOW_MODESET, which
  // cannot be non-blocking); subsequent frames are non-blocking page flips we
  // pace against.
  const bool ring_modeset = c.first_commit;
  const uint32_t flags =
      ring_modeset ? 0U : (DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK);
  // Before the latch below: the vsync provider reads both.
  c.SetFlipFence(scanout_fence.get());
  // Captured above because the branch below clears first_commit: the arm has
  // to know what this commit was, not what the next one will be.
  ScopedFlipArm arm(c.flip_pending, vsync_, !ring_modeset,
                    /*drives_vsync=*/true, /*mirror_source_pending=*/true);
  // Staged before the ioctl, and keyed on ring_modeset for the same reason the
  // arm is: the branch below clears first_commit, so reading it after the
  // commit describes the next frame rather than this one.
  ScopedPresentation pres(c, ring_modeset);
  // For this commit's flip to judge (see judged_target above).
  c.commit_target_ns.store(ring_modeset ? 0 : judged_target,
                           std::memory_order_release);
  // Pass `this` as the flip user_data so the event routes to OnFlipEvent.
  auto report = c.scene->commit(flags, this);
  if (!report) {
    c.commit_target_ns.store(0, std::memory_order_release);
    SettleModeChange(false, IsMasterRevoked(report.error()));
    // EACCES is how a VT switch-out actually reaches us: master is revoked and
    // the commit already in flight fails before libseat's pause callback
    // arrives (drmIsMaster lags it). Expected, so not an error -- but warn
    // while we do not yet know we are paused, or a genuine unexpected revoke
    // would be silent. Eight of these at error level made a normal VT switch
    // read as eight failures.
    if (IsMasterRevoked(report.error())) {
      if (!session_paused_.load(std::memory_order_acquire)) {
        ihs::log::warn(
            "[VulkanDrmBackend] commit: master revoked ({}); skip frame",
            report.error().message());
      }
    } else {
      ihs::log::error("[VulkanDrmBackend] commit: {} (errno {})",
                      report.error().message(), report.error().value());
    }
    pres.Abort();
    return false;
  }
#if BUILD_COMPOSITOR
  NoteArmedPlanes(*report);
#endif
#if defined(UNIT_TEST)
  // The commit is in flight; on the pre-fix ordering the serial still names the
  // previous frame at this point, which is exactly what the flip event would
  // read. A test observes it here.
  if (on_commit_returned_) {
    on_commit_returned_();
  }
#endif
  pres.Commit();
  SettleModeChange(true, false);
  if (!c.rotation_checked && c.rotation != DRM_MODE_ROTATE_0) {
    c.rotation_checked = true;
    c.rotation_on_plane = RotationReachedPlane(c.layer, c.rotation, *report);
  }
  if (c.first_commit) {
    // Blocking modeset: no flip event. Leave the source not-pending so the
    // provider drains the next baton inline and the async loop starts.
    c.NoteModeset();
    c.scanning_slot = static_cast<int>(slot);
    if (c.turn) {
      c.turn_scanning = static_cast<int>(c.turn_target);
    }
  } else {
    // Non-blocking flip: mark the source pending so the provider holds the next
    // baton until OnFlipEvent returns it on vblank.
    c.pending_slot = static_cast<int>(slot);
    if (c.turn) {
      c.turn_pending = static_cast<int>(c.turn_target);
    }
    if (early) {
      c.committed = drawn;
    }
    arm.Commit();
  }

  const uint64_t n = c.frame++;
  // The first frames at info confirm the pipeline started; the periodic one
  // after that is a heartbeat, and a heartbeat at info never stops -- every two
  // seconds for the life of the process, which is tens of thousands of lines a
  // day in a log an operator is meant to read.
  if (n < 3) {
    ihs::log::info(
        "[VulkanDrmBackend] presented frame {} slot {} ({}x{}); ring={}", n,
        slot, store->width(), store->height(), c.slots.size());
  } else if (kHeartbeat && n % 120 == 0) {
    // Debug records are emitted by default, so a heartbeat left on in a release
    // build costs a line every two seconds for the life of the process. Useful
    // while developing, not in the field.
    ihs::log::debug(
        "[VulkanDrmBackend] presented frame {} slot {} ({}x{}); ring={}", n,
        slot, store->width(), store->height(), c.slots.size());
  }

  if (stage_profile_enabled) {
    frame_profile_.Record("VulkanDrmBackend", /*ok=*/true, /*now_ns=*/0,
                          stalled);
    const uint64_t t3 = MonotonicNs();
    c.stages.account(t2 - t1, t1 - t0, t3 - t2, t3 - t0);
    if (c.stages.frames >= kStageWindow) {
      const auto& st = c.stages;
      const auto mean_ms = [](const uint64_t sum, const uint32_t n) {
        return static_cast<double>(sum) / static_cast<double>(n) / 1e6;
      };
      const auto max_ms = [](const uint64_t v) {
        return static_cast<double>(v) / 1e6;
      };
      // Debug, not info: repeats every window for the life of the process.
      ihs::log::debug(
          "[VulkanDrmBackend] stage profile (n={}): barrier={:.2f}ms (max "
          "{:.2f})  wait={:.2f}ms (max {:.2f})  commit={:.2f}ms (max {:.2f})  "
          "total={:.2f}ms (max {:.2f})",
          st.frames, mean_ms(st.barrier_sum, st.frames), max_ms(st.barrier_max),
          mean_ms(st.wait_sum, st.frames), max_ms(st.wait_max),
          mean_ms(st.commit_sum, st.frames), max_ms(st.commit_max),
          mean_ms(st.total_sum, st.frames), max_ms(st.total_max));
      c.stages.reset();
    }
  }
  return true;
}

bool VulkanDrmBackend::CreateInstance(std::string& refusal_reason) {
  VkApplicationInfo app{};
  app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  app.pApplicationName = "ivi-homescreen";
  app.apiVersion = kInstanceApiVersion;

  if (enable_validation_) {
    uint32_t layer_count = 0;
    d().vkEnumerateInstanceLayerProperties(&layer_count, nullptr);
    std::vector<VkLayerProperties> layers(layer_count);
    if (layer_count > 0) {
      d().vkEnumerateInstanceLayerProperties(&layer_count, layers.data());
    }
    constexpr const char* kValidation = "VK_LAYER_KHRONOS_validation";
    for (const auto& l : layers) {
      if (std::strcmp(l.layerName, kValidation) == 0) {
        enabled_instance_layers_.push_back(kValidation);
        enabled_instance_extensions_.push_back(
            VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        break;
      }
    }
    if (enabled_instance_layers_.empty()) {
      ihs::log::warn(
          "[VulkanDrmBackend] validation requested (-d) but "
          "VK_LAYER_KHRONOS_validation is not enumerable; continuing without "
          "validation");
    }
  }

  // Impeller's instance capability check wants VK_KHR_surface plus one entry
  // from a fixed WSI list, and its device check wants VK_KHR_swapchain. None
  // are used -- this backend presents to KMS and creates no VkSurfaceKHR -- but
  // the check reads the list the embedder declares, so declare them. Prefer the
  // candidate that implies no window system; VK_KHR_display is deliberately not
  // among them, as enabling it makes the loader take the display and the
  // backend's own drmSetMaster then fails with EPERM.
  if (ihs::engine_switches::ImpellerActive()) {
    uint32_t avail_n = 0;
    d().vkEnumerateInstanceExtensionProperties(nullptr, &avail_n, nullptr);
    std::vector<VkExtensionProperties> avail(avail_n);
    if (avail_n > 0) {
      d().vkEnumerateInstanceExtensionProperties(nullptr, &avail_n,
                                                 avail.data());
    }
    if (HasExt(avail, "VK_KHR_surface")) {
      enabled_instance_extensions_.push_back("VK_KHR_surface");
      for (const char* wsi :
           {"VK_KHR_portability_enumeration", "VK_KHR_wayland_surface",
            "VK_KHR_xcb_surface", "VK_KHR_xlib_surface"}) {
        if (HasExt(avail, wsi)) {
          enabled_instance_extensions_.push_back(wsi);
          break;
        }
      }
    }
  }
  VkInstanceCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  info.pApplicationInfo = &app;
  info.enabledLayerCount =
      static_cast<uint32_t>(enabled_instance_layers_.size());
  info.ppEnabledLayerNames = enabled_instance_layers_.data();
  info.enabledExtensionCount =
      static_cast<uint32_t>(enabled_instance_extensions_.size());
  info.ppEnabledExtensionNames = enabled_instance_extensions_.data();

  if (d().vkCreateInstance(&info, nullptr, &instance_) != VK_SUCCESS) {
    refusal_reason = "vkCreateInstance failed";
    return false;
  }
  VULKAN_HPP_DEFAULT_DISPATCHER.init(vk::Instance(instance_));
  return true;
}

void VulkanDrmBackend::SetupDebugMessenger() {
  if (enabled_instance_layers_.empty() ||
      d().vkCreateDebugUtilsMessengerEXT == nullptr) {
    return;
  }
  VkDebugUtilsMessengerCreateInfoEXT info{};
  info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
  info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                         VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
  info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                     VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                     VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
  info.pfnUserCallback = DebugUtilsCallback;
  d().vkCreateDebugUtilsMessengerEXT(instance_, &info, nullptr,
                                     &debug_messenger_);
}

bool VulkanDrmBackend::SelectPhysicalDevice(std::string& refusal_reason) {
  uint32_t count = 0;
  d().vkEnumeratePhysicalDevices(instance_, &count, nullptr);
  std::vector<VkPhysicalDevice> devices(count);
  if (count > 0) {
    d().vkEnumeratePhysicalDevices(instance_, &count, devices.data());
  }

  unsigned disp_major = 0;
  unsigned disp_minor = 0;
  drm_kms_vulkan::DrmNodeNumber(drm_device_, disp_major, disp_minor);

  uint64_t best_score = 0;
  std::string last_miss;
  for (VkPhysicalDevice pd : devices) {
    VkPhysicalDeviceProperties props{};
    d().vkGetPhysicalDeviceProperties(pd, &props);

    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ||
        LooksLikeSoftware(props.deviceName)) {
      if (!drm_kms_vulkan::AllowSoftwareRenderer()) {
        last_miss =
            std::string(props.deviceName) + " is a CPU/software renderer";
        continue;
      }
      // Every time, not once: a board running the UI on llvmpipe is a state
      // worth seeing in the log for as long as it lasts.
      ihs::log::warn(
          "[VulkanDrmBackend] accepting software renderer {} because "
          "IVI_DRMVK_ALLOW_SOFTWARE=1. Scanout works; rendering is software "
          "speed. A test and diagnosis setting, not a shipping one.",
          props.deviceName);
    }

    // The Flutter engine's Skia backend requires a Vulkan 1.1 device. Reject a
    // 1.0 device here (e.g. some virtio/gfxstream Turnip stacks expose only
    // 1.0) so the backend refuses with a clear reason instead of the engine
    // fatally aborting during renderer init.
    if (props.apiVersion < VK_API_VERSION_1_1) {
      last_miss = std::string(props.deviceName) + " exposes Vulkan " +
                  std::to_string(VK_VERSION_MAJOR(props.apiVersion)) + "." +
                  std::to_string(VK_VERSION_MINOR(props.apiVersion)) +
                  " (the Flutter Vulkan renderer requires 1.1)";
      continue;
    }

    uint32_t ext_count = 0;
    d().vkEnumerateDeviceExtensionProperties(pd, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> exts(ext_count);
    if (ext_count > 0) {
      d().vkEnumerateDeviceExtensionProperties(pd, nullptr, &ext_count,
                                               exts.data());
    }
    // The modifier extension (and image_format_list, which it needs) can be
    // missing: such a device scans out linear images from a contiguous heap.
    const auto modifier_only = [](const char* e) {
      return std::strcmp(e, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) ==
                 0 ||
             std::strcmp(e, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME) == 0;
    };
    bool has_all = true;
    bool has_modifiers = true;
    for (const char* req : kRequiredDeviceExtensions) {
      if (!HasExt(exts, req)) {
        if (modifier_only(req)) {
          has_modifiers = false;
          continue;
        }
        has_all = false;
        last_miss = std::string(props.deviceName) + " missing " + req;
        break;
      }
    }
    if (!has_all) {
      continue;
    }
    // The VeriSilicon driver lists the modifier extension and reports LINEAR
    // for every query -- the format list, its features, the created image --
    // yet renders an explicit-LINEAR image in its own tiling, which the display
    // then scans out as stripes. A plain VK_IMAGE_TILING_LINEAR image renders
    // correctly, so take the path for a GPU without modifiers.
    bool modifiers_unusable = false;
    if (has_modifiers && props.vendorID == kVendorIdVsi) {
      has_modifiers = false;
      modifiers_unusable = true;
    }

    uint32_t qf_count = 0;
    d().vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    if (qf_count > 0) {
      d().vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, qfs.data());
    }
    uint32_t gfx_family = UINT32_MAX;
    for (uint32_t i = 0; i < qfs.size(); ++i) {
      if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
        gfx_family = i;
        break;
      }
    }
    if (gfx_family == UINT32_MAX) {
      last_miss = std::string(props.deviceName) + " has no graphics queue";
      continue;
    }

    // A DRM-node match against the scanout device dominates (render on the GPU
    // that drives the display); then prefer discrete GPUs; then a larger max
    // image dimension.
    uint64_t score = 1;
    if (HasExt(exts, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME) &&
        (disp_major != 0 || disp_minor != 0)) {
      VkPhysicalDeviceDrmPropertiesEXT drm{};
      drm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
      VkPhysicalDeviceProperties2 p2{};
      p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
      p2.pNext = &drm;
      d().vkGetPhysicalDeviceProperties2(pd, &p2);
      const bool primary_match =
          drm.hasPrimary &&
          static_cast<unsigned>(drm.primaryMajor) == disp_major &&
          static_cast<unsigned>(drm.primaryMinor) == disp_minor;
      const bool render_match =
          drm.hasRender &&
          static_cast<unsigned>(drm.renderMajor) == disp_major &&
          static_cast<unsigned>(drm.renderMinor) == disp_minor;
      if (primary_match || render_match) {
        score += 1ULL << 40;
      }
    }
    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
      score += 1ULL << 30;
    }
    score += props.limits.maxImageDimension2D;

    if (score > best_score) {
      best_score = score;
      physical_device_ = pd;
      graphics_queue_family_ = gfx_family;
      enabled_device_extensions_.clear();
      for (const char* e : kRequiredDeviceExtensions) {
        if (has_modifiers || !modifier_only(e)) {
          enabled_device_extensions_.push_back(e);
        }
      }
      has_drm_modifiers_ = has_modifiers;
      modifiers_unusable_ = modifiers_unusable;
    }
  }
  if (modifiers_unusable_) {
    ihs::log::info(
        "[VulkanDrmBackend] this driver renders explicit-modifier images in "
        "its own tiling; using linear images without modifiers");
  }

  if (physical_device_ == VK_NULL_HANDLE) {
    refusal_reason =
        "no Vulkan physical device supports zero-copy dma-buf scanout" +
        (last_miss.empty() ? std::string()
                           : std::string(" (") + last_miss + ")");
    return false;
  }
  return true;
}

bool VulkanDrmBackend::CreateLogicalDevice(std::string& refusal_reason) {
  // Query which optional sync features the selected device offers so the
  // feature chain only enables what is present.
  VkPhysicalDeviceTimelineSemaphoreFeatures timeline_supported{};
  timeline_supported.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
  // Also probe pipelineCreationCacheControl: a platform-view engine that adopts
  // this device (e.g. the Mapbox Maps SDK) creates its pipeline cache with
  // EXTERNALLY_SYNCHRONIZED, which needs this feature to be valid.
  VkPhysicalDevicePipelineCreationCacheControlFeatures
      cache_control_supported{};
  cache_control_supported.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES;
  timeline_supported.pNext = &cache_control_supported;
  VkPhysicalDeviceSynchronization2Features sync2_supported{};
  sync2_supported.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
  sync2_supported.pNext = &timeline_supported;
  VkPhysicalDeviceFeatures2 features2{};
  features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  features2.pNext = &sync2_supported;
  d().vkGetPhysicalDeviceFeatures2(physical_device_, &features2);

  // Not a refusal. The device is usable without it -- see
  // kOptionalDeviceExtensions -- so record it and enable it only if present,
  // the same way timelineSemaphore below has always been treated.
  caps_.has_synchronization2 = sync2_supported.synchronization2 == VK_TRUE;

  VkPhysicalDeviceSynchronization2Features sync2_enable{};
  sync2_enable.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
  sync2_enable.synchronization2 = VK_TRUE;
  VkPhysicalDeviceTimelineSemaphoreFeatures timeline_enable{};
  timeline_enable.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
  timeline_enable.timelineSemaphore = VK_TRUE;
  // Chain head depends on what the device has: without synchronization2 the
  // struct must not be chained at all, or vkCreateDevice is asked to enable a
  // feature from an extension that was never enabled.
  const void* features_chain = nullptr;
  if (timeline_supported.timelineSemaphore == VK_TRUE) {
    features_chain = &timeline_enable;
  }
  if (caps_.has_synchronization2) {
    sync2_enable.pNext = const_cast<void*>(features_chain);
    features_chain = &sync2_enable;
  }

  constexpr float priority = 1.0f;
  VkDeviceQueueCreateInfo queue_info{};
  queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
  queue_info.queueFamilyIndex = graphics_queue_family_;
  queue_info.queueCount = 1;
  queue_info.pQueuePriorities = &priority;

  VkPhysicalDeviceFeatures device_features{};
  // A platform-view engine that adopts this device creates anisotropic samplers
  // and uses dual-source blending; enable those when the device offers them so
  // such an engine renders validation-clean. Harmless to the compositor.
  device_features.samplerAnisotropy = features2.features.samplerAnisotropy;
  device_features.dualSrcBlend = features2.features.dualSrcBlend;

  VkDeviceCreateInfo device_info{};
  device_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  device_info.pNext = features_chain;
  device_info.queueCreateInfoCount = 1;
  device_info.pQueueCreateInfos = &queue_info;
  // Required by Impeller's device check; unused on this presentation path.
  if (ihs::engine_switches::ImpellerActive()) {
    uint32_t dev_ext_n = 0;
    d().vkEnumerateDeviceExtensionProperties(physical_device_, nullptr,
                                             &dev_ext_n, nullptr);
    std::vector<VkExtensionProperties> dev_exts(dev_ext_n);
    if (dev_ext_n > 0) {
      d().vkEnumerateDeviceExtensionProperties(physical_device_, nullptr,
                                               &dev_ext_n, dev_exts.data());
    }
    if (HasExt(dev_exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
      enabled_device_extensions_.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    }
  }

  // The optional set, enabled only where present. A plugin reads these back
  // through IhsVulkanContext::device_extensions and gates on what it finds, so
  // leaving one out where the device lacks it is the contract working, not a
  // capability lost.
  {
    uint32_t opt_n = 0;
    d().vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &opt_n,
                                             nullptr);
    std::vector<VkExtensionProperties> opt_exts(opt_n);
    if (opt_n > 0) {
      d().vkEnumerateDeviceExtensionProperties(physical_device_, nullptr,
                                               &opt_n, opt_exts.data());
    }
    for (const char* opt : kOptionalDeviceExtensions) {
      if (HasExt(opt_exts, opt) &&
          std::find_if(enabled_device_extensions_.begin(),
                       enabled_device_extensions_.end(), [opt](const char* e) {
                         return std::strcmp(e, opt) == 0;
                       }) == enabled_device_extensions_.end()) {
        enabled_device_extensions_.push_back(opt);
      }
    }
  }
  device_info.enabledExtensionCount =
      static_cast<uint32_t>(enabled_device_extensions_.size());
  device_info.ppEnabledExtensionNames = enabled_device_extensions_.data();
  device_info.pEnabledFeatures = &device_features;

  // Enable pipelineCreationCacheControl (and its extension) when the device
  // offers both, so an adopting engine's externally-synchronized pipeline cache
  // is valid. Declared at function scope so it outlives vkCreateDevice.
  VkPhysicalDevicePipelineCreationCacheControlFeatures cache_control_enable{};
  cache_control_enable.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES;
  if (cache_control_supported.pipelineCreationCacheControl == VK_TRUE) {
    uint32_t ext_count = 0;
    d().vkEnumerateDeviceExtensionProperties(physical_device_, nullptr,
                                             &ext_count, nullptr);
    std::vector<VkExtensionProperties> avail(ext_count);
    if (ext_count > 0) {
      d().vkEnumerateDeviceExtensionProperties(physical_device_, nullptr,
                                               &ext_count, avail.data());
    }
    if (HasExt(avail, VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME)) {
      enabled_device_extensions_.push_back(
          VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME);
      // push_back may reallocate, so refresh the pointer/count on device_info.
      device_info.enabledExtensionCount =
          static_cast<uint32_t>(enabled_device_extensions_.size());
      device_info.ppEnabledExtensionNames = enabled_device_extensions_.data();
      cache_control_enable.pipelineCreationCacheControl = VK_TRUE;
      cache_control_enable.pNext = const_cast<void*>(device_info.pNext);
      device_info.pNext = &cache_control_enable;
    }
  }

  if (d().vkCreateDevice(physical_device_, &device_info, nullptr, &device_) !=
      VK_SUCCESS) {
    refusal_reason = "vkCreateDevice failed";
    return false;
  }
  VULKAN_HPP_DEFAULT_DISPATCHER.init(vk::Device(device_));
  d().vkGetDeviceQueue(device_, graphics_queue_family_, 0, &graphics_queue_);
  // Before anything can submit. The trampolines look the mutex up by queue, so
  // an unregistered queue passes through unlocked and serializes nothing.
  ihs::vulkan::QueueInterposer::RegisterQueue(device_, graphics_queue_,
                                              &queue_mutex_);
  return true;
}

void VulkanDrmBackend::PopulateCaps() {
  VkPhysicalDeviceProperties props{};
  d().vkGetPhysicalDeviceProperties(physical_device_, &props);
  caps_.device_name = props.deviceName;
  caps_.vendor_id = props.vendorID;
  caps_.device_id = props.deviceID;
  caps_.api_version = props.apiVersion;
  caps_.max_image_2d = props.limits.maxImageDimension2D;

  uint32_t ext_count = 0;
  d().vkEnumerateDeviceExtensionProperties(physical_device_, nullptr,
                                           &ext_count, nullptr);
  std::vector<VkExtensionProperties> exts(ext_count);
  if (ext_count > 0) {
    d().vkEnumerateDeviceExtensionProperties(physical_device_, nullptr,
                                             &ext_count, exts.data());
  }
  caps_.has_physical_device_drm =
      HasExt(exts, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
  caps_.has_global_priority = HasExt(exts, "VK_EXT_global_priority") ||
                              HasExt(exts, "VK_KHR_global_priority");

  // Query the actual timelineSemaphore feature bit rather than inferring it
  // from the API version or extension list — Mesa Turnip, for one, exposes it
  // on a device whose advertised properties would not imply it.
  VkPhysicalDeviceTimelineSemaphoreFeatures timeline{};
  timeline.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
  VkPhysicalDeviceFeatures2 timeline_features2{};
  timeline_features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  timeline_features2.pNext = &timeline;
  d().vkGetPhysicalDeviceFeatures2(physical_device_, &timeline_features2);
  caps_.has_timeline_semaphore = timeline.timelineSemaphore == VK_TRUE;

  VkPhysicalDeviceDriverProperties driver{};
  driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
  VkPhysicalDeviceProperties2 p2{};
  p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  p2.pNext = &driver;
  d().vkGetPhysicalDeviceProperties2(physical_device_, &p2);
  caps_.driver_name = driver.driverName;
  caps_.driver_id = driver.driverID;
  if (ihs::engine_switches::ImpellerActive() &&
      SlowUnderImpeller(driver.driverID, p2.properties.driverVersion)) {
    ihs::log::warn("[VulkanDrmBackend] {}", kSlowUnderImpellerWarning);
  }

  VkPhysicalDeviceMemoryProperties mem{};
  d().vkGetPhysicalDeviceMemoryProperties(physical_device_, &mem);
  for (uint32_t i = 0; i < mem.memoryTypeCount; ++i) {
    if (mem.memoryTypes[i].propertyFlags &
        VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) {
      caps_.has_lazy_transient = true;
      break;
    }
  }

  uint32_t qf_count = 0;
  d().vkGetPhysicalDeviceQueueFamilyProperties(physical_device_, &qf_count,
                                               nullptr);
  std::vector<VkQueueFamilyProperties> qfs(qf_count);
  if (qf_count > 0) {
    d().vkGetPhysicalDeviceQueueFamilyProperties(physical_device_, &qf_count,
                                                 qfs.data());
  }
  if (graphics_queue_family_ < qfs.size()) {
    caps_.graphics_queue_count = qfs[graphics_queue_family_].queueCount;
  }
  for (const auto& qf : qfs) {
    const bool transfer = (qf.queueFlags & VK_QUEUE_TRANSFER_BIT) != 0;
    const bool graphics = (qf.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
    const bool compute = (qf.queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
    if (transfer && !graphics && !compute) {
      caps_.has_dedicated_transfer_queue = true;
      break;
    }
  }

  caps_.zero_copy_supported = true;
}

void VulkanDrmBackend::Teardown() {
  if (primary_ != nullptr) {
    return;  // the device, queue and instance are the primary's
  }
  if (graphics_queue_ != VK_NULL_HANDLE) {
    ihs::vulkan::QueueInterposer::UnregisterQueue(graphics_queue_);
    graphics_queue_ = VK_NULL_HANDLE;
  }
  if (device_ != VK_NULL_HANDLE) {
    d().vkDestroyDevice(device_, nullptr);
    device_ = VK_NULL_HANDLE;
  }
  if (debug_messenger_ != VK_NULL_HANDLE &&
      d().vkDestroyDebugUtilsMessengerEXT != nullptr) {
    d().vkDestroyDebugUtilsMessengerEXT(instance_, debug_messenger_, nullptr);
    debug_messenger_ = VK_NULL_HANDLE;
  }
  if (instance_ != VK_NULL_HANDLE) {
    d().vkDestroyInstance(instance_, nullptr);
    instance_ = VK_NULL_HANDLE;
  }
}

// ── Backend interface ──────────────────────────────────────────────────────
// The Flutter Vulkan renderer drives a fixed-size scanout target, so resize is
// driven by the discovered mode rather than these call sites; they satisfy the
// vtable and the FlutterView wiring.

void VulkanDrmBackend::Resize(size_t /*index*/,
                              Engine* /*flutter_engine*/,
                              int32_t /*width*/,
                              int32_t /*height*/) {}

void VulkanDrmBackend::CreateSurface(size_t /*index*/,
                                     struct wl_surface* /*surface*/,
                                     int32_t /*width*/,
                                     int32_t /*height*/) {}

bool VulkanDrmBackend::TextureMakeCurrent() {
  return false;
}

bool VulkanDrmBackend::TextureClearCurrent() {
  return false;
}

uint32_t VulkanDrmBackend::PlatformViewLatchLeadNs() const {
  return compositor_
             ? compositor_->pv_latch_lead_ns.load(std::memory_order_acquire)
             : 0;
}

void VulkanDrmBackend::PublishLatchLead() {
  // The plane-layer path takes platform-view buffers when it plans the frame,
  // so it waits for no window and cannot say.
  CompositorState& c = *compositor_;
  const bool planes = plane_layers_ && !plane_layers_latched_off_;
  c.pv_latch_lead_ns.store(
      planes ? 0U
             : static_cast<uint32_t>(std::min<uint64_t>(
                   c.effective_window_ns.load(std::memory_order_relaxed),
                   UINT32_MAX)),
      std::memory_order_release);
}

uint64_t VulkanDrmBackend::GetKmsDevice() const {
  // The leased fd when there is one; drm_device_ names the same node.
  struct stat st{};
  const bool ok = injected_fd_ >= 0 ? ::fstat(injected_fd_, &st) == 0
                                    : ::stat(drm_device_.c_str(), &st) == 0;
  return ok && S_ISCHR(st.st_mode) ? static_cast<uint64_t>(st.st_rdev) : 0;
}

bool VulkanDrmBackend::GetVulkanContext(BackendVulkanContext* out) const {
  if (out == nullptr || device_ == VK_NULL_HANDLE) {
    return false;
  }
  out->instance = instance_;
  out->physical_device = physical_device_;
  out->device = device_;
  out->queue = graphics_queue_;
  out->queue_family_index = graphics_queue_family_;
  // The INTERPOSED loader (not the raw d().vkGetInstanceProcAddr): a plugin
  // reusing the shared queue must resolve vkQueue* through the locking
  // trampolines, or its submits race the engine's and this backend's on the
  // one graphics queue (issue #208).
  out->get_instance_proc_addr =
      reinterpret_cast<void*>(&PluginInstanceProcAddr);
  out->device_extensions = enabled_device_extensions_.data();
  out->device_extension_count = enabled_device_extensions_.size();
  out->api_version = UsableApiVersion(physical_device_);
  out->instance_extensions = enabled_instance_extensions_.data();
  out->instance_extension_count = enabled_instance_extensions_.size();
  // samplerYcbcrConversion is not requested at device creation here.
  out->sampler_ycbcr_conversion = false;
  return true;
}

FlutterRendererConfig VulkanDrmBackend::GetRenderConfig() {
  FlutterRendererConfig config{};
  config.type = kVulkan;
  config.vulkan.struct_size = sizeof(FlutterVulkanRendererConfig);
  config.vulkan.version = VK_MAKE_VERSION(1, 1, 0);
  config.vulkan.instance = instance_;
  config.vulkan.physical_device = physical_device_;
  config.vulkan.device = device_;
  config.vulkan.queue_family_index = graphics_queue_family_;
  config.vulkan.queue = graphics_queue_;
  config.vulkan.enabled_instance_extension_count =
      enabled_instance_extensions_.size();
  config.vulkan.enabled_instance_extensions =
      enabled_instance_extensions_.data();
  config.vulkan.enabled_device_extension_count =
      enabled_device_extensions_.size();
  config.vulkan.enabled_device_extensions = enabled_device_extensions_.data();
  config.vulkan.get_instance_proc_address_callback =
      GetInstanceProcAddressCallback;
  config.vulkan.get_next_image_callback = GetNextImageCb;
  config.vulkan.present_image_callback = PresentImageCb;
  config.vulkan.external_texture_frame_callback =
      ExternalVulkanTextureFrameCallback;
  return config;
}

bool VulkanDrmBackend::EngineRendersImpeller() {
  // Asked again until the engine library is at hand (FlutterView looks it up
  // before a backend is built, Engine loads it later), then kept.
  const void* engine = LibFlutterEngine::Address();
  if (engine == nullptr) {
    return false;
  }
  static const bool can = ihs::vulkan::EngineRendersImpellerIntoStores(engine);
  return can;
}

bool VulkanDrmBackend::UsesCompositor() const {
#if BUILD_COMPOSITOR
  if (compositor_mode_ == drm_config::Compositor::kGl ||
      compositor_mode_ == drm_config::Compositor::kRoot) {
    return false;
  }
  // Impeller needs an engine that renders it into Vulkan backing stores
  // (3.52 and later); --drm-compositor planes takes the compositor regardless.
  return !ihs::engine_switches::ImpellerActive() ||
         compositor_mode_ == drm_config::Compositor::kPlanes ||
         EngineRendersImpeller();
#else
  return false;
#endif
}

bool VulkanDrmBackend::AddOutput(const std::string& connector_name,
                                 const int64_t view_id,
                                 const int rotation,
                                 const std::string& device,
                                 const std::string& mode) {
  if (primary_ != nullptr || !compositor_) {
    return false;
  }
  // Outputs are added before the engine is loaded; FlutterView has had its
  // library looked up by then (LibFlutterEngine::Peek), so this is settled.
  if (!UsesCompositor()) {
    ihs::log::warn(
        "[VulkanDrmBackend] output '{}' not added: presenting through the root "
        "surface, which has one view. Under Impeller that is an engine before "
        "3.52; run Skia, or pass --drm-compositor planes to take the "
        "compositor anyway",
        connector_name);
    return false;
  }
  // A lease can hold several connectors and their CRTCs (#1008); the
  // outputs it holds are driven on its fd. Another card is not in it.
  if (injected_fd_ >= 0 && !device.empty() &&
      !homescreen::DrmSession::SameDevice(device, drm_device_)) {
    ihs::log::warn(
        "[VulkanDrmBackend] output '{}' on {} not added: a lease holds the "
        "outputs of one card",
        connector_name, device);
    return false;
  }
  if (rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270) {
    ihs::log::error(
        "[VulkanDrmBackend] output '{}': rotation {} is not a quarter turn",
        connector_name, rotation);
    return false;
  }
  const bool other_card =
      !device.empty() &&
      !homescreen::DrmSession::SameDevice(device, drm_device_);
  auto output = std::unique_ptr<VulkanDrmBackend>(new VulkanDrmBackend(
      other_card ? device : drm_device_, enable_validation_,
      /*session=*/nullptr, mode, connector_name, rotation));
  // The constructor took the root-surface slot; that is the primary's.
  VulkanDrmBackend* expected = output.get();
  s_active_.compare_exchange_strong(expected, this, std::memory_order_acq_rel);
  output->primary_ = this;
  output->view_id_ = view_id;
  output->other_card_ = other_card;
  // Inside a lease: its fd, scoped to the leased objects, and its revocation
  // gate, so a revoke stops every output it holds.
  output->injected_fd_ = injected_fd_;
  output->fd_owner_ = fd_owner_;
  output->lease_revoked_ = lease_revoked_;
  output->shared_device_ = other_card ? nullptr : shared_device_;
  output->explicit_sync_pref_ = explicit_sync_pref_;
  output->compositor_mode_ = compositor_mode_;
  output->instance_ = instance_;
  output->physical_device_ = physical_device_;
  output->device_ = device_;
  output->graphics_queue_family_ = graphics_queue_family_;
  output->graphics_queue_ = graphics_queue_;
  output->has_drm_modifiers_ = has_drm_modifiers_;
  output->modifiers_unusable_ = modifiers_unusable_;
  output->caps_ = caps_;
  output->enabled_device_extensions_ = enabled_device_extensions_;
  // One set of plane claims per card, shared by every output on it (#1005).
  if (!other_card) {
    if (!plane_claims_) {
      plane_claims_ = std::make_shared<drm_kms_vulkan::PlaneClaims>();
    }
    output->plane_claims_ = plane_claims_;
  } else {
    for (const auto& o : extra_outputs_) {
      if (o->other_card_ &&
          homescreen::DrmSession::SameDevice(o->drm_device_, device)) {
        output->plane_claims_ = o->plane_claims_;
        break;
      }
    }
    if (!output->plane_claims_) {
      output->plane_claims_ = std::make_shared<drm_kms_vulkan::PlaneClaims>();
    }
  }
  // The CRTCs already driven on the card it is on.
  if (!other_card) {
    output->taken_crtcs_.push_back(scanout_crtc_id_);
  }
  for (const auto& o : extra_outputs_) {
    if (homescreen::DrmSession::SameDevice(o->drm_device_,
                                           output->drm_device_)) {
      output->taken_crtcs_.push_back(o->scanout_crtc_id_);
    }
  }
  std::string err;
  if (!output->SetupCompositor(err)) {
    ihs::log::error("[VulkanDrmBackend] output '{}' (view {}) not added: {}",
                    connector_name, view_id, err);
    return false;
  }
#if BUILD_COMPOSITOR
  {
    // Platform views registered before this output existed.
    const std::lock_guard<std::mutex> lock(compositor_surfaces_mu_);
    for (const auto& [id, surface] : compositor_surfaces_) {
      output->KeepSurface(id, surface);
    }
  }
#endif
  extra_outputs_.push_back(std::move(output));
  return true;
}

Backend::ViewOutputSpec VulkanDrmBackend::SpecForView() const {
  drmModeModeInfo mode{};
  {
    const std::lock_guard<std::mutex> lock(mode_mu_);
    mode = mode_change_pending_.load(std::memory_order_acquire) ? pending_mode_
                                                                : scanout_mode_;
  }
  const uint32_t period_ns =
      ModeRefreshPeriodNs(mode.clock, mode.htotal, mode.vtotal);
  return ViewOutputSpec{
      view_id_,
      width_,
      height_,
      PhysicalOutputSize{mode.hdisplay, mode.vdisplay, scanout_width_mm_,
                         scanout_height_mm_},
      period_ns > 0 ? 1e9 / static_cast<double>(period_ns) : 0.0,
      scanout_connector_name_};
}

homescreen::ViewInput VulkanDrmBackend::InputForView(
    const int64_t view_id) const {
  homescreen::ViewInput input;
  input.view_id = view_id;
  for (const auto& o : extra_outputs_) {
    if (o->view_id_ != view_id) {
      continue;
    }
    input.width = static_cast<int32_t>(o->width_);
    input.height = static_cast<int32_t>(o->height_);
    input.rotation = o->rotation_;
    if (auto* hw = o->drm_cursor()) {
      input.cursor = hw;
      input.shape_sink = hw;
    } else if (auto* drawn = o->composited_cursor()) {
      input.gl_cursor = drawn;
      input.shape_sink = drawn;
    }
  }
  return input;
}

std::vector<Backend::ViewOutputSpec> VulkanDrmBackend::AdditionalViews() const {
  std::vector<ViewOutputSpec> specs;
  specs.reserve(extra_outputs_.size());
  for (const auto& o : extra_outputs_) {
    specs.push_back(o->SpecForView());
  }
  return specs;
}

std::optional<Backend::ViewOutputSpec>
VulkanDrmBackend::OnAdditionalOutputReconfigured(
    const std::string_view connector_name,
    const std::string_view device) {
  for (auto& o : extra_outputs_) {
    const bool on_card =
        device.empty() ? !o->other_card_
                       : o->other_card_ && homescreen::DrmSession::SameDevice(
                                               device, o->drm_device_);
    if (on_card && o->compositor_ &&
        o->scanout_connector_name_ == connector_name) {
      return o->OnOutputReconfigured() ? std::optional(o->SpecForView())
                                       : std::nullopt;
    }
  }
  return std::nullopt;
}

std::optional<int64_t> VulkanDrmBackend::OnAdditionalOutputRemoved(
    const std::string_view connector_name,
    const std::string_view device) {
  for (auto& o : extra_outputs_) {
    const bool on_card =
        device.empty() ? !o->other_card_
                       : o->other_card_ && homescreen::DrmSession::SameDevice(
                                               device, o->drm_device_);
    if (!on_card || o->scanout_connector_name_ != connector_name) {
      continue;
    }
    if (o->unplugged_.exchange(true, std::memory_order_acq_rel)) {
      return std::nullopt;  // already parked
    }
    ihs::log::info(
        "[VulkanDrmBackend] output '{}' (view {}) went away; dropping its "
        "frames until it is back",
        o->scanout_connector_name_, o->view_id_);
    if (o->other_card_) {
      ReleaseCardIfUnused(o->drm_device_);
    }
    return o->view_id_;
  }
  return std::nullopt;
}

VulkanDrmBackend* VulkanDrmBackend::CardOwner(
    const std::string_view device) const {
  // Sharing an fd, the owner is the one that reads its flips.
  for (const auto& o : extra_outputs_) {
    if (o && o->other_card_ && o->compositor_ && o->owns_card_fd_ &&
        homescreen::DrmSession::SameDevice(o->drm_device_, device)) {
      return o.get();
    }
  }
  return nullptr;
}

void VulkanDrmBackend::DetachFromCard() {
  CompositorState& c = *compositor_;
  // The card's reader is still running and lands the last flip.
  (void)c.AwaitFlip();
  c.flip_pending.store(false, std::memory_order_release);
  ihs::vulkan::QueueInterposer::DeviceWaitIdle(device_, d().vkDeviceWaitIdle);
#if HAVE_DRM_CURSOR
  if (cursor_) {
    cursor_->Detach();
  }
#endif
#if BUILD_COMPOSITOR
  // Cached per image view, and a new view can take a freed one's handle.
  if (layer_compositor_) {
    layer_compositor_->ClearFramebuffers();
  }
  if (turn_compositor_) {
    turn_compositor_->ClearFramebuffers();
  }
#if BUILD_HUD
  if (hud_cursor_compositor_) {
    hud_cursor_compositor_->ClearFramebuffers();
  }
#endif
  DropPlaneLayers(c);
  plane_backoff_.Accepted();
  plane_layers_latched_off_ = false;
#endif
#if BUILD_HUD
  if (hud_) {
    hud_->DropFramebuffers();
  }
#endif
  if (c.layer) {
    c.scene->remove_layer(*c.layer);
    c.layer.reset();
  }
  // Hands back what the platform views' producers are waiting for.
  c.ring = nullptr;
  c.scene.reset();
#if BUILD_COMPOSITOR
  DrainDeferredScanoutReleases(c);
#endif
  c.ring_owner.reset();
  for (auto& [store, engine_owned, scene_source] : c.slots) {
    scene_source.reset();
    if (engine_owned) {
      offscreen_.push_back({std::move(store), true});
    }
  }
  for (auto& store : c.retired) {
    offscreen_.push_back({std::move(store), true});
  }
  offscreen_modifiers_ = c.turn ? c.render_modifiers : c.scanout_modifiers;
  {
    const std::lock_guard<std::mutex> lock(mode_mu_);
    mode_change_pending_.store(false, std::memory_order_release);
  }
  mode_unconfirmed_ = false;
  reverting_extent_.store(false, std::memory_order_release);
  if (plane_claims_) {
    plane_claims_->Release(this);
  }
}

void VulkanDrmBackend::ReleaseCardIfUnused(const std::string& device) {
  std::vector<VulkanDrmBackend*> on_card;
  for (const auto& o : extra_outputs_) {
    if (!o->other_card_ ||
        !homescreen::DrmSession::SameDevice(o->drm_device_, device)) {
      continue;
    }
    if (!o->unplugged_.load(std::memory_order_acquire)) {
      return;
    }
    if (o->compositor_) {
      on_card.push_back(o.get());
    }
  }
  VulkanDrmBackend* const owner = CardOwner(device);
  if (owner == nullptr) {
    return;  // given up already
  }
  const int fd = owner->compositor_->device.fd();
  {
    const std::lock_guard<std::mutex> lock(outputs_mu_);
    for (VulkanDrmBackend* o : on_card) {
      o->DetachFromCard();
    }
    // Before anything here waits for a flip on that fd itself.
    owner->compositor_->StopFlipReader();
    for (VulkanDrmBackend* o : on_card) {
      if (o != owner) {
        o->compositor_.reset();
      }
    }
    // Drops master and closes the fd when it is ours.
    owner->compositor_.reset();
    owner->owns_card_fd_ = false;
    owner->own_card_master_ = false;
  }
  if (session_ != nullptr) {
    session_->ReleaseDevice(owner->drm_device_, fd);
  }
  ihs::log::info(
      "[VulkanDrmBackend] released {}: none of its outputs is connected",
      device);
}

bool VulkanDrmBackend::ReacquireCard(VulkanDrmBackend& output) {
  const auto unavailable = [&output](const std::string& why) {
    ihs::log::warn(
        "[VulkanDrmBackend] output '{}' (view {}) is back, but cannot be set "
        "up: {}. Trying again at the next connector event",
        output.connector_name_, output.view_id_, why);
    return false;
  };
  VulkanDrmBackend* const owner = CardOwner(output.drm_device_);
  int taken_fd = -1;
  if (owner != nullptr) {
    output.reopened_card_.emplace(
        drm::Device::from_fd(owner->compositor_->device.fd()));
  } else if (session_ != nullptr) {
    taken_fd = session_->TakeDevice(output.drm_device_);
    if (taken_fd < 0) {
      return unavailable("the session would not give " + output.drm_device_);
    }
    output.reopened_card_.emplace(drm::Device::from_fd(taken_fd));
  } else {
    auto dev = drm::Device::open(output.drm_device_);
    if (!dev) {
      return unavailable("drm::Device::open: " + dev.error().message());
    }
    if (drmSetMaster(dev->fd()) != 0) {
      return unavailable("cannot be DRM master on " + output.drm_device_ +
                         ": " + std::strerror(errno));
    }
    output.reopened_card_.emplace(std::move(dev.value()));
    output.own_card_master_ = true;
  }
  (void)output.reopened_card_->enable_universal_planes();
  (void)output.reopened_card_->enable_atomic();
  output.taken_crtcs_.clear();
  for (const auto& o : extra_outputs_) {
    if (o.get() != &output && o->compositor_ &&
        homescreen::DrmSession::SameDevice(o->drm_device_,
                                           output.drm_device_)) {
      output.taken_crtcs_.push_back(o->scanout_crtc_id_);
    }
  }
  std::string err;
  bool ok = false;
  {
    const std::lock_guard<std::mutex> lock(outputs_mu_);
    ok = output.SetupCompositor(err);
    if (ok) {
      // Free the buffers the engine has handed back; the rest go as it does.
      ihs::vulkan::QueueInterposer::DeviceWaitIdle(device_,
                                                   d().vkDeviceWaitIdle);
      output.offscreen_.erase(
          std::remove_if(
              output.offscreen_.begin(), output.offscreen_.end(),
              [](const OffscreenStore& o) { return !o.engine_owned; }),
          output.offscreen_.end());
      output.session_paused_.store(
          session_paused_.load(std::memory_order_acquire),
          std::memory_order_release);
    }
  }
  if (!ok) {
    output.compositor_.reset();
    output.reopened_card_.reset();
    output.own_card_master_ = false;
    output.owns_card_fd_ = false;
    if (taken_fd >= 0) {
      session_->ReleaseDevice(output.drm_device_, taken_fd);
    }
    return unavailable(err);
  }
  return true;
}

std::optional<Backend::ViewOutputSpec>
VulkanDrmBackend::OnAdditionalOutputReturned(
    const std::string_view connector_name,
    const std::string_view device) {
  for (auto& o : extra_outputs_) {
    const bool on_card =
        device.empty() ? !o->other_card_
                       : o->other_card_ && homescreen::DrmSession::SameDevice(
                                               device, o->drm_device_);
    if (!on_card || o->scanout_connector_name_ != connector_name ||
        !o->unplugged_.load(std::memory_order_acquire)) {
      continue;
    }
    if (!o->compositor_) {
      if (!o->other_card_ || !ReacquireCard(*o)) {
        return std::nullopt;
      }
      o->unplugged_.store(false, std::memory_order_release);
      return o->SpecForView();
    }
    const int fd = o->compositor_->device.fd();
    drmModeConnector* connector =
        drmModeGetConnector(fd, o->scanout_connector_id_);
    const bool connected = connector != nullptr &&
                           connector->connection == DRM_MODE_CONNECTED &&
                           connector->count_modes > 0;
    if (connector != nullptr) {
      drmModeFreeConnector(connector);
    }
    if (!connected) {
      return std::nullopt;  // still gone; its next event may bring it
    }
    // Whatever the CRTC was left doing, the next commit re-establishes it, as
    // after a session resume; then the gate opens.
    o->ResumeOutput(fd, /*after_unplug=*/true);
    // The mode it comes back at, picked as a reconfigure picks it. Before the
    // gate opens: another monitor need not have the old one.
    o->OnOutputReconfigured();
    o->unplugged_.store(false, std::memory_order_release);
    return o->SpecForView();
  }
  return std::nullopt;
}

std::vector<std::string> VulkanDrmBackend::OtherCards() const {
  std::vector<std::string> cards;
  for (const auto& o : extra_outputs_) {
    if (o->other_card_ &&
        std::none_of(cards.begin(), cards.end(), [&](const std::string& c) {
          return homescreen::DrmSession::SameDevice(c, o->drm_device_);
        })) {
      cards.push_back(o->drm_device_);
    }
  }
  return cards;
}

FlutterCompositor VulkanDrmBackend::GetCompositorConfig() {
  FlutterCompositor compositor{};
  compositor.struct_size = sizeof(FlutterCompositor);
  // Engines up to and including 3.47 cannot turn a Vulkan backing store into
  // an Impeller render target: embedder.cc logs "Unimplemented" for
  // kFlutterBackingStoreTypeVulkan and rasterization fails outright, leaving a
  // dead panel (flutter/flutter#187525). The engine exposes no way to ask, so
  // under Impeller the compositor is opt-in: --drm-compositor planes selects it
  // for an engine that has the render target, and anything else presents
  // through the root surface -- get_next_image / present_image, which this
  // backend implements. Platform views do not reach a KMS plane on that path,
  // so it is a real reduction, logged rather than silent.
  const bool impeller = ihs::engine_switches::ImpellerActive();
  if (compositor_mode_ == drm_config::Compositor::kGl ||
      compositor_mode_ == drm_config::Compositor::kRoot) {
    ihs::log::info(
        "[VulkanDrmBackend] --drm-compositor gl or root: presenting through "
        "the root "
        "surface; platform-view layers will not reach a KMS plane");
    return compositor;
  }
  if (!UsesCompositor()) {
    ihs::log::warn(
        "[VulkanDrmBackend] Impeller: presenting through the root surface, not "
        "the compositor. Platform-view layers will not reach a KMS plane. This "
        "engine does not render Impeller into Vulkan backing stores (Flutter "
        "3.52 and later do); run Skia if you need them. --drm-compositor "
        "planes takes the compositor anyway.");
    return compositor;
  }
  if (impeller && EngineRendersImpeller()) {
    ihs::log::info(
        "[VulkanDrmBackend] Impeller: using the compositor; this engine "
        "renders into Vulkan backing stores");
  } else if (impeller) {
    ihs::log::warn(
        "[VulkanDrmBackend] Impeller: using the compositor (--drm-compositor "
        "planes), though this engine does not appear to render Impeller into "
        "Vulkan backing stores. If so, it presents nothing here.");
  }
#if BUILD_COMPOSITOR
  compositor.user_data = this;
  compositor.create_backing_store_callback = CreateBackingStoreCb;
  compositor.collect_backing_store_callback = CollectBackingStoreCb;
  // present_view, not present_layers: the engine requires it to add a view,
  // and each view's layers go to the output showing that view (#968).
  compositor.present_view_callback = PresentViewCb;
  // Force a fresh backing store each frame so the engine cycles through the
  // scanout ring (rendering into a free buffer while KMS scans another) rather
  // than reusing one buffer — the basis for tear-free, vsync-paced present.
  compositor.avoid_backing_store_cache = true;
#else
  // BUILD_COMPOSITOR=OFF means no compositor, the same as the Impeller branch
  // above: the engine presents through the root surface instead. This used to
  // register the callbacks regardless, so the option compiled out the overlay
  // blend and the surface registry but left the engine on the compositor path
  // -- it changed what a layer stack could contain, not whether one was used.
  // drm_kms_egl has always guarded this block; this backend now matches.
  ihs::log::info(
      "[VulkanDrmBackend] built without BUILD_COMPOSITOR; presenting through "
      "the root surface. Platform-view layers will not reach a KMS plane.");
#endif
  return compositor;
}

bool VulkanDrmBackend::OnOutputReconfigured() {
  if (primary_ == nullptr &&
      unplugged_.exchange(false, std::memory_order_acq_rel)) {
    // Parked because the display took no mode we had (ParkOutput); it may be
    // another one now.
    reverting_extent_.store(false, std::memory_order_release);
    vsync_.SetSourcePending(false);
    KickFrameForModeChange();
  }
  drmModeModeInfo driving{};
  {
    const std::lock_guard<std::mutex> lock(mode_mu_);
    driving = scanout_mode_;
  }
  if (driving.clock == 0) {
    return false;  // nothing latched yet, so nothing to compare
  }

  drm_kms_vulkan::ScanoutTarget target{};
  std::string err;
  // On the fd that drives the display: the kernel probes a connector's modes
  // again only for the master, and any other fd can read the last monitor's.
  const bool discovered = drm_kms_vulkan::DiscoverScanoutTarget(
      compositor_->device.fd(), scanout_fourcc_, mode_spec_,
      scanout_connector_id_, target, err);
  if (!discovered) {
    ihs::log::warn(
        "[VulkanDrmBackend] reconfigure: cannot re-resolve connector {}: {}; "
        "keeping {}x{}",
        scanout_connector_id_, err, driving.hdisplay, driving.vdisplay);
    return false;
  }
  // A different display on the same connector can bring a different physical
  // size with the same mode; PhysicalSize() has to follow it.
  bool size_changed = false;
  if (target.connector_id == scanout_connector_id_) {
    size_changed = target.width_mm != scanout_width_mm_ ||
                   target.height_mm != scanout_height_mm_;
    scanout_width_mm_ = target.width_mm;
    scanout_height_mm_ = target.height_mm;
  }
  const ModeDivergence diverged = RequestModeChange(target.mode);
  return diverged != ModeDivergence::kNone || size_changed;
}

VulkanDrmBackend::ModeDivergence VulkanDrmBackend::RequestModeChange(
    const drmModeModeInfo& mode) {
  drmModeModeInfo driving{};
  {
    const std::lock_guard<std::mutex> lock(mode_mu_);
    // Against a change already latched, if there is one: asking twice for the
    // same mode before the raster thread has applied it is not a second change.
    driving = mode_change_pending_.load(std::memory_order_acquire)
                  ? pending_mode_
                  : scanout_mode_;
  }
  const uint32_t driving_ns =
      ModeRefreshPeriodNs(driving.clock, driving.htotal, driving.vtotal);
  const uint32_t wanted_ns =
      ModeRefreshPeriodNs(mode.clock, mode.htotal, mode.vtotal);
  const ModeDivergence diverged =
      ClassifyDivergence(driving.hdisplay, driving.vdisplay, driving_ns,
                         mode.hdisplay, mode.vdisplay, wanted_ns);

  if (diverged == ModeDivergence::kNone) {
    ihs::log::debug(
        "[VulkanDrmBackend] reconfigure: connector {} still {}x{}@{}ns",
        scanout_connector_id_, driving.hdisplay, driving.vdisplay, driving_ns);
    return diverged;
  }

  // Latch it for the raster thread, which is the one thread that touches the
  // scene, and get a frame out so it has a commit to apply it on.
  if (diverged == ModeDivergence::kExtent) {
    ihs::log::info(
        "[VulkanDrmBackend] output '{}' (view {}) {}x{} at {} ns -> {}x{} at "
        "{} ns; adopting it with the first frame drawn at that size",
        scanout_connector_name_, view_id_, driving.hdisplay, driving.vdisplay,
        driving_ns, mode.hdisplay, mode.vdisplay, wanted_ns);
    // What the view is laid out at, for the caller to pass on.
    std::tie(width_, height_) = RenderExtent(mode);
  } else {
    ihs::log::info(
        "[VulkanDrmBackend] {}x{} timing changed, {} ns -> {} ns; "
        "re-modesetting on the next present",
        mode.hdisplay, mode.vdisplay, driving_ns, wanted_ns);
  }
  {
    const std::lock_guard<std::mutex> lock(mode_mu_);
    pending_mode_ = mode;
    mode_change_pending_.store(true, std::memory_order_release);
  }
  // What the engine is told, now: the app re-reports the display as soon as
  // this returns, which is before the raster thread has applied anything.
  // Pacing follows when the modeset goes out.
  mode_period_ns_.store(wanted_ns, std::memory_order_release);
  KickFrameForModeChange();
  return diverged;
}

void VulkanDrmBackend::KickFrameForModeChange() {
  // The engine's baton and handle are the primary's.
  VulkanDrmBackend& engine_side = primary_ != nullptr ? *primary_ : *this;
  if (engine_side.vsync_.DeliverParkedBaton()) {
    return;
  }
  if (auto* engine =
          engine_side.engine_handle_.load(std::memory_order_acquire)) {
    engine_side.ScheduleFrameOnPlatform(engine);
  }
}

FlutterEngineResult VulkanDrmBackend::ScheduleFrameOnPlatform(
    FLUTTER_API_SYMBOL(FlutterEngine) engine) const {
  // The engine expects ScheduleFrame on the platform thread (#959). Posted,
  // not waited for, so a flip or resume path never blocks on that thread; a
  // failure there is logged where it happens.
  auto* runner = platform_task_runner_.load(std::memory_order_acquire);
  if (runner == nullptr) {
    return LibFlutterEngine->ScheduleFrame(engine);
  }
  runner->Post([engine]() {
    if (const auto r = LibFlutterEngine->ScheduleFrame(engine); r != kSuccess) {
      ihs::log::warn("[VulkanDrmBackend] ScheduleFrame failed (rc={})",
                     static_cast<int>(r));
    }
  });
  return kSuccess;
}

std::pair<uint32_t, uint32_t> VulkanDrmBackend::RenderExtent(
    const drmModeModeInfo& mode) const {
  if (rotation_ == 90 || rotation_ == 270) {
    return {mode.vdisplay, mode.hdisplay};
  }
  return {mode.hdisplay, mode.vdisplay};
}

std::optional<drmModeModeInfo> VulkanDrmBackend::PendingExtentMode() const {
  if (!mode_change_pending_.load(std::memory_order_acquire)) {
    return std::nullopt;
  }
  const std::lock_guard<std::mutex> lock(mode_mu_);
  if (pending_mode_.hdisplay == scanout_mode_.hdisplay &&
      pending_mode_.vdisplay == scanout_mode_.vdisplay) {
    return std::nullopt;
  }
  return pending_mode_;
}

bool VulkanDrmBackend::ExtentUnconfirmed() const {
  return mode_unconfirmed_ &&
         (mode_before_change_.hdisplay != scanout_mode_.hdisplay ||
          mode_before_change_.vdisplay != scanout_mode_.vdisplay);
}

void VulkanDrmBackend::ParkOutput(const std::string_view why) {
  ihs::log::error(
      "[VulkanDrmBackend] output '{}' (view {}): {}; dropping its frames "
      "until its connector changes",
      scanout_connector_name_, view_id_, why);
  unplugged_.store(true, std::memory_order_release);
}

void VulkanDrmBackend::HoldParkedFrame() {
  // No flip follows a dropped frame. The first output's flips pace the engine,
  // so without this it would draw frames for nobody as fast as it can; the
  // stall detector still lets one through now and then, for the other views.
  if (primary_ == nullptr) {
    vsync_.SetSourcePending(true);
  }
}

void VulkanDrmBackend::SetExtentRevertedHandler(std::function<void()> handler) {
  const std::lock_guard<std::mutex> lock(mode_mu_);
  extent_reverted_ = std::move(handler);
}

void VulkanDrmBackend::GiveUpExtent(const drmModeModeInfo& previous,
                                    const std::string_view why) {
  // Parked, an additional output costs only its own view. The first one paces
  // the engine, so go back to the mode that worked; once.
  if (primary_ != nullptr ||
      reverting_extent_.exchange(true, std::memory_order_acq_rel)) {
    ParkOutput(why);
    return;
  }
  ihs::log::error("[VulkanDrmBackend] {}; going back to {}x{}", why,
                  previous.hdisplay, previous.vdisplay);
  auto revert = [this, previous]() {
    std::function<void()> handler;
    {
      const std::lock_guard<std::mutex> lock(mode_mu_);
      if (mode_change_pending_.load(std::memory_order_acquire)) {
        // Another display since: its mode is the one to try.
        reverting_extent_.store(false, std::memory_order_release);
        return;
      }
      handler = extent_reverted_;
    }
    RequestModeChange(previous);
    if (handler) {
      handler();
    }
  };
  if (auto* runner = platform_task_runner_.load(std::memory_order_acquire);
      runner != nullptr && runner->GetStrandContext() != nullptr) {
    runner->Post(std::move(revert));
  } else {
    revert();
  }
}

void VulkanDrmBackend::AdoptExtent(const drmModeModeInfo& mode) {
  CompositorState& c = *compositor_;
  const drmModeModeInfo previous = scanout_mode_;
  // The buffers for the old mode are gone by the time this can fail, so the
  // first output takes the new one as driven and is sent back from there.
  const auto give_up = [&](const std::string_view why) {
    if (primary_ == nullptr) {
      const std::lock_guard<std::mutex> lock(mode_mu_);
      scanout_mode_ = mode;
      if (pending_mode_.hdisplay == mode.hdisplay &&
          pending_mode_.vdisplay == mode.vdisplay) {
        mode_change_pending_.store(false, std::memory_order_release);
      }
    }
    GiveUpExtent(previous, why);
  };
  // The frame KMS is still flipping to is one of the buffers below.
  (void)c.AwaitFlip();
  ihs::vulkan::QueueInterposer::DeviceWaitIdle(device_, d().vkDeviceWaitIdle);

  // Framebuffers go with the layers, then the images behind them. The output
  // is dark from here to the modeset that follows, as it is in any modeset.
#if BUILD_COMPOSITOR
  DropPlaneLayers(c);
  plane_backoff_.Accepted();  // what was turned down was the old size
  // Cached per image view, and a new view can take a freed one's handle.
  if (layer_compositor_) {
    layer_compositor_->ClearFramebuffers();
  }
#if BUILD_HUD
  if (hud_cursor_compositor_) {
    hud_cursor_compositor_->ClearFramebuffers();
  }
#endif
#endif
#if BUILD_HUD
  if (hud_) {
    hud_->DropFramebuffers();
  }
#endif
  if (c.layer) {
    c.scene->remove_layer(*c.layer);
    c.layer.reset();
  }
  c.ring = nullptr;
  c.ring_owner.reset();
  c.turn_targets.clear();
  for (auto& [store, engine_owned, scene_source] : c.slots) {
    scene_source.reset();
    if (engine_owned) {
      c.retired.push_back(std::move(store));
    }
  }
  c.slots.clear();
  c.key_to_slot.clear();
  c.scanning_slot = -1;
  c.pending_slot = -1;
  c.turn_scanning = -1;
  c.turn_pending = -1;
  c.turn_target = 0;
  c.plane_scanning_slots.clear();
  c.plane_pending_slots.clear();

  c.crtc_width = mode.hdisplay;
  c.crtc_height = mode.vdisplay;
  std::tie(c.width, c.height) = RenderExtent(mode);
  if (c.turn) {
    c.turn = DisplayRotation{rotation_, static_cast<int32_t>(c.width),
                             static_cast<int32_t>(c.height),
                             static_cast<int32_t>(c.crtc_width),
                             static_cast<int32_t>(c.crtc_height)};
    if (std::string err; !CreateTurnTargets(c, err)) {
      give_up(err);
      return;
    }
  }
  // Binds the scene to it, and takes a refresh latched since as well.
  if (!ApplyPendingModeChange(/*extent_ready=*/true)) {
    give_up("the scene cannot be bound to the new mode");
  }
}

bool VulkanDrmBackend::ApplyPendingModeChange(const bool extent_ready) {
  drmModeModeInfo mode{};
  drmModeModeInfo driving{};
  // Latched since this present began; the buffers are still the old size.
  if (!extent_ready && PendingExtentMode()) {
    return true;
  }
  {
    const std::lock_guard<std::mutex> lock(mode_mu_);
    if (!mode_change_pending_.exchange(false, std::memory_order_acq_rel)) {
      return true;
    }
    mode = pending_mode_;
    driving = scanout_mode_;
  }
  // Changed and changed back before a frame went out. The CRTC already has
  // this timing, and a modeset for it would blank the panel for nothing.
  if (mode.hdisplay == driving.hdisplay && mode.vdisplay == driving.vdisplay &&
      ModeRefreshPeriodNs(mode.clock, mode.htotal, mode.vtotal) ==
          ModeRefreshPeriodNs(driving.clock, driving.htotal, driving.vtotal)) {
    return true;
  }
  if (!BindMode(mode)) {
    return false;
  }
  // Until the modeset commit succeeds this is only what we asked for.
  mode_before_change_ = driving;
  mode_unconfirmed_ = true;
  return true;
}

bool VulkanDrmBackend::BindMode(const drmModeModeInfo& mode) {
  CompositorState& c = *compositor_;
  // Same fd, same CRTC and connector, new MODE_ID blob. The scene drops what
  // it cached about the old binding and makes its next commit carry
  // ALLOW_MODESET.
  auto report = c.scene->rebind(scanout_crtc_id_, scanout_connector_id_, mode);
  if (!report) {
    // Documented as leaving the scene part-rebound. Nothing here can rebuild
    // it; say so, and let the commit that follows report what the kernel
    // makes of it.
    ihs::log::error(
        "[VulkanDrmBackend] mode change: scene rebind failed ({}); still "
        "driving the old timing",
        report.error().message());
    mode_period_ns_.store(c.period_ns.load(std::memory_order_acquire),
                          std::memory_order_release);
    return false;
  }
  if (!report->empty()) {
    ihs::log::warn(
        "[VulkanDrmBackend] mode change: the scene flagged {} layer(s) for "
        "the new mode; the next present rebuilds them",
        report->incompatibilities.size());
  }
  // The commit this runs ahead of is the modeset: blocking, with no flip
  // event, exactly as the first commit and the one after a resume are.
  c.first_commit = true;
  c.plane_topology_changed = true;

  const uint32_t timing_ns =
      ModeRefreshPeriodNs(mode.clock, mode.htotal, mode.vtotal);
  const uint32_t period_ns = timing_ns > 0 ? timing_ns : 16'666'667U;
  {
    const std::lock_guard<std::mutex> lock(mode_mu_);
    scanout_mode_ = mode;
    // Unless something newer is latched, in which case that is what the
    // engine has been told and what the next commit applies.
    if (!mode_change_pending_.load(std::memory_order_acquire)) {
      mode_period_ns_.store(timing_ns, std::memory_order_release);
    }
  }
  c.period_ns.store(period_ns, std::memory_order_release);
  vsync_.SetPeriodNs(period_ns);
  PublishLatchLead();
  return true;
}

void VulkanDrmBackend::SettleModeChange(const bool committed,
                                        const bool master_revoked) {
  if (!mode_unconfirmed_) {
    return;
  }
  CompositorState& c = *compositor_;
  if (committed) {
    mode_unconfirmed_ = false;
    reverting_extent_.store(false, std::memory_order_release);
    ihs::log::info(
        "[VulkanDrmBackend] mode changed to {}x{}, refresh period now {} ns",
        scanout_mode_.hdisplay, scanout_mode_.vdisplay,
        c.period_ns.load(std::memory_order_acquire));
    return;
  }
  if (master_revoked) {
    return;  // says nothing about the mode; resume modesets with it again
  }
  if (ExtentUnconfirmed()) {
    // Another resolution: the buffers for the old one are gone and the view is
    // laid out at the new one, so going back is another change of both.
    mode_unconfirmed_ = false;
    GiveUpExtent(mode_before_change_, "the display refused the new resolution");
    return;
  }
  // The display refused the timing. A failed atomic commit changes nothing,
  // so the CRTC is still on the old one: bind the scene back to it, or every
  // commit from here would be the same refused modeset.
  mode_unconfirmed_ = false;
  ihs::log::error(
      "[VulkanDrmBackend] the display refused the new timing ({} ns); going "
      "back to {} ns",
      c.period_ns.load(std::memory_order_acquire),
      ModeRefreshPeriodNs(mode_before_change_.clock, mode_before_change_.htotal,
                          mode_before_change_.vtotal));
  (void)BindMode(mode_before_change_);
}
