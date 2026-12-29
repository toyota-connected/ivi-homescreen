/*
 * Copyright 2021-2022 Toyota Connected North America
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
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

// clang-format off
// Include order is load-bearing: the generated protocol client header defines
// the linux_dmabuf_unstable_v1::client traits that the shipped wl/ helpers
// below reference, so it must precede them — clang-format must not reorder.
#include "backend/vulkan/impeller_stores.h"
#include "linux_dmabuf_client.hpp"  // generated (linux_dmabuf_unstable_v1::client)
#include <wl/linux_dmabuf.hpp>      // shipped interface tables + wl_iface()
#include <wl/dmabuf_feedback.hpp>   // wl::DmabufFeedback, wl::FeedbackSnapshot
// clang-format on

#include "vsync/wayland_vsync_provider.h"

// Use vulkan.hpp's convenient proc table and resolver.
#define VULKAN_HPP_NO_EXCEPTIONS 1
#define VK_USE_PLATFORM_WAYLAND_KHR 1
#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include "vulkan/vulkan.hpp"

#include "vulkan/vulkan_wayland.h"

#include "backend/backend.h"
#include "backend/common/frame_queue_governor.h"
#include "backend/common/late_frame_catch_up.h"
#include "backend/wayland_vulkan/compositor_mode.h"
#include "backend/wayland_vulkan/surface_size_latch.h"
#include "config/common.h"
#include "third_party/flutter/shell/platform/embedder/embedder.h"

#if BUILD_COMPOSITOR
#include <memory>
#include <unordered_map>

#include "backend/backing_store_pool.h"
#include "backend/wayland_vulkan/vulkan_backing_store.h"
#include "view/compositor_surface_interface.h"
#include "view/mutation_stack.h"
#endif

class Display;
class TaskRunner;

namespace wl_vulkan {
class DmabufImage;
class WlDmabufBuffer;
class ExplicitSync;
class LayerCompositor;
}  // namespace wl_vulkan

namespace ihs::hud {
class VulkanHud;
}  // namespace ihs::hud

class WaylandVulkanBackend final : public Backend {
 public:
  // @p shell_display may be null in headless / test contexts; the
  // wp_presentation handle for vsync_callback is read from it at
  // construction. The raw wl_display* is the same one returned by
  // shell_display->GetDisplay() — passed separately because Vulkan WSI
  // creation needs it before any Display lookup happens.
  WaylandVulkanBackend(Display* shell_display,
                       wl_display* display,
                       uint32_t width,
                       uint32_t height,
                       bool enable_validation_layers);

  ~WaylandVulkanBackend() override;

  /**
   * @brief Per-backend FlutterVsyncCallback.
   *
   * Returns @c &VsyncTrampoline iff (a) the compositor advertised
   * wp_presentation, (b) the announced clock_id is CLOCK_MONOTONIC,
   * and (c) @c IVI_VK_VSYNC is not @c 0. Otherwise returns nullptr and
   * Flutter falls back to its internal wall-clock scheduler.
   */
  [[nodiscard]] VsyncCallback GetVsyncCallback() const override;

  /// When the window samples platform views' frames, before the vblank its
  /// commit aims at, from the vsync provider's takes (0 until it has seen
  /// one).
  [[nodiscard]] uint32_t PlatformViewLatchLeadNs() const override {
    return vsync_ != nullptr ? vsync_->LatchLeadNs() : 0;
  }
  // |Backend|
  ivi::IVsyncProvider* FrameClockSource() override { return vsync_; }

  /// From the host's presentation feedback for commits that took views'
  /// frames; see WaylandVsyncProvider::LatchToDisplayNs.
  [[nodiscard]] uint32_t PlatformViewLatchToDisplayNs() const override {
    return vsync_ != nullptr ? vsync_->LatchToDisplayNs() : 0;
  }

  /// The compositor's dma-buf feedback main_device (v4+), or 0 without one.
  [[nodiscard]] uint64_t GetCompositorDevice() const override {
    std::lock_guard<std::mutex> lock(fb_mu_);
    return static_cast<uint64_t>(fb_snapshot_.main_device);
  }

  /**
   * @brief Stash the engine handle for the wp_presentation_feedback
   * path. Captured atomically because dispatch may read it from
   * Display's event_thread_ when the listener fires.
   */
  void SetEngineHandle(FLUTTER_API_SYMBOL(FlutterEngine) engine) override {
    engine_handle_ = engine;
    if (vsync_) {
      vsync_->SetEngine(engine_handle_, platform_task_runner_);
    }
  }

  /**
   * @brief Stash the platform task runner so @c FlutterEngineOnVsync can
   * be marshalled onto its strand. Required because the listener for
   * @c wp_presentation_feedback.presented fires on Display's event_thread_,
   * and Flutter rejects @c OnVsync from any thread other than the engine's
   * run thread.
   */
  void SetPlatformTaskRunner(TaskRunner* runner) override {
    platform_task_runner_ = runner;
    if (vsync_) {
      vsync_->SetEngine(engine_handle_, platform_task_runner_);
    }
  }

  /**
   * @brief Cancel outstanding wp_presentation_feedback objects so
   * listeners can't fire after the engine has destructed. Called from
   * @c FlutterView::~FlutterView before the engine destructs.
   */
  void SetVsyncParked(const bool parked) override {
    if (vsync_ != nullptr) {
      vsync_->SetParked(parked);
    }
  }

  void StopVsyncMonitor() override;

  /**
   * @brief Resize Flutter engine Window size
   * @param[in] index No use
   * @param[in] engine Pointer to Flutter engine
   * @param[in] width Set window width
   * @param[in] height Set window height
   * @return void
   * @relation
   * wayland
   */
  void Resize(size_t index,
              Engine* engine,
              int32_t width,
              int32_t height) override;

  /**
   * @brief Create Vulkan surface
   * @param[in] index No use
   * @param[in] surface Pointer to surface
   * @param[in] width Set surface width
   * @param[in] height Set surface height
   * @return void
   * @relation
   * wayland
   */
  void CreateSurface(size_t index,
                     wl_surface* surface,
                     int32_t width,
                     int32_t height) override;

  /**
   * @brief Get FlutterRendererConfig
   * @return FlutterRendererConfig
   * @retval Pointer to FlutterRendererConfig
   * @relation
   * wayland
   */
  FlutterRendererConfig GetRenderConfig() override;

  /**
   * @brief Get FlutterCompositor
   * @return FlutterCompositor
   * @retval Pointer to FlutterCompositor
   * @relation
   * wayland
   */
  FlutterCompositor GetCompositorConfig() override;

  /// --wayland-compositor.  Set before the engine starts: GetCompositorConfig
  /// reads it.  See compositor_mode.h.
  void SetCompositorMode(const wl_vulkan::CompositorMode mode) {
    compositor_mode_ = mode;
  }

  // An added view's surface (#964): a VkSurfaceKHR and swapchain of its own on
  // @p surface, presented through present_view_callback. Needs
  // BUILD_COMPOSITOR; without it the view is refused.
  bool CreateViewSurface(int64_t view_id,
                         wl_surface* surface,
                         int32_t width,
                         int32_t height) override;
  void ResizeView(int64_t view_id, int32_t width, int32_t height) override;
  void DestroyViewSurface(int64_t view_id) override;

  // Expose this backend's Vulkan handles so a platform-view plugin can render
  // into a VkImage on the same device Flutter uses (mirrors GetEglContext for
  // EGL plugins). Always available once the device is created.
  bool GetVulkanContext(BackendVulkanContext* out) const override;

  bool TextureMakeCurrent() override;

  bool TextureClearCurrent() override;

#if BUILD_COMPOSITOR
  /// Register a platform-view compositor surface. Called from the platform
  /// thread; must be paired with @c UnregisterCompositorSurface.
  void RegisterCompositorSurface(
      FlutterPlatformViewIdentifier id,
      std::shared_ptr<ICompositorSurface> surface) override;

  void UnregisterCompositorSurface(FlutterPlatformViewIdentifier id) override;

  void ResizeCompositorSurface(FlutterPlatformViewIdentifier id,
                               int32_t width,
                               int32_t height) override;

  void ScheduleDeferredDestroy(std::function<void()> fn) override;

  [[nodiscard]] bool HasDmaBufExport() const { return dma_buf_export_ok_; }
#endif

 private:
  wl_vulkan::CompositorMode compositor_mode_{wl_vulkan::CompositorMode::kAuto};
  // Whether GetCompositorConfig handed the engine the compositor.
  bool uses_compositor_{false};
  static constexpr VkPresentModeKHR kPreferredPresentMode =
      VK_PRESENT_MODE_FIFO_KHR;

  std::vector<const char*> enabled_instance_extensions_{};
  std::vector<const char*> enabled_device_extensions_{};
  std::vector<const char*> enabled_layer_extensions_{};
  VkInstance instance_{};
  VkSurfaceKHR surface_{};

  VkPhysicalDevice physical_device_{};
  VkPhysicalDeviceFeatures physical_device_features_{};
  VkPhysicalDeviceMemoryProperties physical_device_memory_properties_{};
  VkDevice device_{};
  uint32_t queue_family_index_{};
  VkQueue queue_{};
  // samplerYcbcrConversion was enabled on device_ (reported to plugins and
  // used to gate YCbCr external textures).
  bool sampler_ycbcr_conversion_{false};
  // VkQueue access (vkQueueSubmit / vkQueuePresentKHR / vkQueueWaitIdle) must
  // be externally synchronized per the Vulkan spec. The present/get-next-image
  // callbacks run on the Flutter raster thread while init, swapchain
  // (re)creation and the one-shot blit/transfer helpers can touch the same
  // single queue from the platform thread; serialize every queue op on this.
  // The Flutter engine's own submissions on queue_ (raster thread) take this
  // same mutex via the vkQueue* trampolines installed by
  // GetInstanceProcAddressCallback / QueueInterposer (issue #208).
  mutable std::mutex queue_mutex_{};

  bool debugUtilsSupported_{};
  bool enable_validation_layers_;
  bool surfaceSupported_{};
  bool waylandSurfaceSupported_{};

  VkSurfaceFormatKHR surface_format_{};
  VkSwapchainKHR swapchain_{};
  VkCommandPool swapchain_command_pool_{};
  std::vector<VkImage> swapchain_images_;
  // The extent the swapchain images were actually created at (the surface's
  // currentExtent, which can differ from width_/height_ mid-resize). The blend
  // path sizes its framebuffer to this so it matches the image views.
  VkExtent2D swapchain_extent_{};
  // Color-attachment views of swapchain_images_ (same order), used to blend the
  // layer stack directly into the swapchain on the WSI path (platform-view
  // frames). Created in InitializeSwapChain, destroyed with the swapchain.
  std::vector<VkImageView> swapchain_image_views_;
  std::vector<VkCommandBuffer> present_transition_buffers_;
  // One present-transition semaphore per swapchain image. Per-image (rather
  // than a single shared semaphore) so the non-compositor present path does
  // not need a full vkQueueWaitIdle drain every frame: a given image's
  // semaphore is only reused once that image is re-acquired, which already
  // implies its previous presentation completed.
  std::vector<VkSemaphore> present_transition_semaphores_;
  VkFence image_ready_fence_{};
  uint32_t last_image_index_{};

  bool resize_pending_;
  // Rasterizer thread only, like the swapchain they describe. Once a swapchain
  // has been built, failing to build another is a rebuild failing at runtime,
  // which skips frames rather than ending the process. A lost surface stays
  // lost (VK_ERROR_SURFACE_LOST_KHR is permanent for a VkSurfaceKHR), so after
  // one no rebuild is tried again.
  bool swapchain_built_{false};
  bool surface_lost_{false};

  wl_display* wl_display_;
  uint32_t width_;
  uint32_t height_;

  /**
   * @brief Create Vulkan instance
   * @return void
   * @relation
   * wayland
   */
  void createInstance();

  /**
   * @brief Setup Vulkan debug callback
   * @return void
   * @relation
   * wayland
   */
  void setupDebugMessenger();

  /**
   * @brief Find a compatible Vulkan physical device
   * @return void
   * @relation
   * wayland
   */
  void findPhysicalDevice();

  /**
   * @brief Create Vulkan logical device
   * @return void
   * @relation
   * wayland
   */
  void createLogicalDevice();

  /**
   * @brief Initialize Vulkan swapchain
   * @return bool
   * @retval true Normal end
   * @retval false Abnormal end
   * @relation
   * wayland
   */
  bool InitializeSwapChain();

  /**
   * @brief Rebuild the swapchain if a resize is pending or the last rebuild
   * failed
   * @return false when there is no swapchain to present to; the caller skips
   * the frame
   */
  bool EnsureSwapChain();

  /**
   * @brief Check a surface query made while building the swapchain
   * @param[in] call Name of the Vulkan call, for the log
   * @param[in] result Its result
   * @return true on success. On the first build a failure aborts as before; on
   * a rebuild it is logged, a lost surface is remembered, and false is
   * returned
   */
  bool SurfaceQueryOk(const char* call, VkResult result);

  /**
   * @brief Callback to get the next Vulkan image
   * @param[in] user_data Pointer to User data
   * @param[in] frame_info No use
   * @return FlutterVulkanImage
   * @retval Next Vulkan image
   * @relation
   * wayland
   */
  static FlutterVulkanImage GetNextImageCallback(
      void* user_data,
      const FlutterFrameInfo* frame_info);

  /**
   * @brief Callback to queue Vulkan image for presentation
   * @param[in] user_data Pointer to User data
   * @param[in] image No use
   * @return bool
   * @retval true Normal end
   * @retval false Abnormal end
   * @relation
   * wayland
   */
  static bool PresentCallback(void* user_data, const FlutterVulkanImage* image);

  /**
   * @brief Callback to Get instance Process Address
   * @param[in] user_data Pointer to User data
   * @param[in] instance Vulkan instance handle
   * @param[in] procname Process name
   * @return void*
   * @retval Instance Process Address
   * @relation
   * wayland
   */
  static void* GetInstanceProcAddressCallback(
      void* user_data,
      FlutterVulkanInstanceHandle instance,
      const char* procname);

  // Plugin-facing vkGetInstanceProcAddr handed out by GetVulkanContext: like
  // GetInstanceProcAddressCallback (the engine's loader) but in the
  // PFN_vkGetInstanceProcAddr shape, it swaps vkQueue* entry points for the
  // shared-queue locking trampolines so a plugin reusing the device serializes
  // its submits with the engine and this backend (issue #208).
  static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
  PluginInstanceProcAddr(VkInstance instance, const char* procname);

  VkDebugReportCallbackEXT mDebugCallback = VK_NULL_HANDLE;
  VkDebugUtilsMessengerEXT mDebugMessenger = VK_NULL_HANDLE;

  /**
   * @brief Callback to VK_EXT_debug_utils
   * @param[in] severity Bitmask of VkDebugUtilsMessageSeverityFlagBitsEXT
   * @param[in] types No use
   * @param[in] cb_data Structure specifying parameters returned to the callback
   * @param[in] pUserData No use
   * @return VkBool32
   * @retval VK_FALSE Abnormal end
   * @relation
   * wayland
   */
  static VKAPI_ATTR VkBool32

      VKAPI_CALL
      debugUtilsCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                         VkDebugUtilsMessageTypeFlagsEXT types,
                         const VkDebugUtilsMessengerCallbackDataEXT* cb_data,
                         void* pUserData);

  /**
   * @brief Callback to VK_EXT_debug_report
   * @param[in] flags Bitmask of VkDebugReportFlagBitsEXT
   * @param[in] objectType No use
   * @param[in] object No use
   * @param[in] location No use
   * @param[in] messageCode No use
   * @param[in] pLayerPrefix The name of the component
   * @param[in] pMessage Output message
   * @param[in] pUserData No use
   * @return VkBool32
   * @retval VK_FALSE Abnormal end
   * @relation
   * wayland
   */
  static VKAPI_ATTR VkBool32

      VKAPI_CALL
      debugReportCallback(VkDebugReportFlagsEXT flags,
                          VkDebugReportObjectTypeEXT objectType,
                          uint64_t object,
                          size_t location,
                          int32_t messageCode,
                          const char* pLayerPrefix,
                          const char* pMessage,
                          void* pUserData);

  /**
   * @brief Callback to output information "CollectBackingStore"
   * @param[in] renderer No use
   * @param[in] user_data No use
   * @return bool
   * @retval true Normal end
   * @retval false Abnormal end
   * @relation
   * internal
   */
  static bool CollectBackingStore(const FlutterBackingStore* store,
                                  void* user_data);

  /**
   * @brief Callback to output information "CreateBackingStore"
   * @param[in] config No use
   * @param[in] backing_store_out No use
   * @param[in] user_data No use
   * @return bool
   * @retval true Normal end
   * @retval false Abnormal end
   * @relation
   * internal
   */
  static bool CreateBackingStore(const FlutterBackingStoreConfig* config,
                                 FlutterBackingStore* backing_store_out,
                                 void* user_data);

  /**
   * @brief Callback to output information "PresentLayers"
   * @param[in] layers No use
   * @param[in] layers_count No use
   * @param[in] user_data No use
   * @return bool
   * @retval true Normal end
   * @retval false Abnormal end
   * @relation
   * internal
   */
  static bool PresentLayers(const FlutterLayer** layers,
                            size_t layers_count,
                            void* user_data);

  // Whether the zero-copy dma-buf present path is active (see the DmabufSlot
  // ring below). Declared outside BUILD_COMPOSITOR because CreateSurface reads
  // it to decide whether to create the WSI swapchain, which is compiled on
  // every configuration; it can only ever become true under BUILD_COMPOSITOR.
  bool dmabuf_present_active_{false};
  // Surface size in surface coordinates, written by the Wayland event thread
  // and consumed by the raster thread. Its own type so that handoff is
  // testable without a compositor -- see surface_size_latch.h and
  // test/unit_test/surface_size_latch-test. Zero until the window has declared
  // a mapping; nothing is claimed before then.
  wl_vulkan::SurfaceSizeLatch surface_size_;

#if BUILD_COMPOSITOR
  bool dma_buf_export_ok_{false};
  // Queried once after device creation; disabled when the build or the driver
  // does not support an exportable backing store.
  VulkanStoreExportPlan store_export_plan_{};

  BackingStorePool<VulkanBackingStore> m_store_pool;
  // See the matching comment in WaylandEglBackend — Register/Unregister
  // fire on the platform thread, PresentLayers reads on the rasterizer
  // thread. Held only across map access; plugin callbacks run lock-free.
  mutable std::mutex m_compositor_surfaces_mu_;
  std::unordered_map<FlutterPlatformViewIdentifier,
                     std::shared_ptr<ICompositorSurface>>
      m_compositor_surfaces;

  // Keeps shared ownership while the engine holds the store.
  std::unordered_map<VulkanBackingStore*, std::shared_ptr<VulkanBackingStore>>
      m_alive_stores;

  // Under Impeller the engine collects a store with the GPU still at work on
  // it, and says it is done through the store's destruction callback: the
  // store goes back to the pool only then.  Collected stores wait here.
  bool gate_stores_{false};
  ihs::vulkan::StoreDestructionGate store_gate_;
  std::vector<std::shared_ptr<VulkanBackingStore>> m_collected_stores;
  // Hands every waiting store the engine is done with back to the pool.
  void ReleaseFinishedStores();

  bool CreateBackingStoreImpl(const FlutterBackingStoreConfig* config,
                              FlutterBackingStore* store_out);
  bool CollectBackingStoreImpl(const FlutterBackingStore* store);
  bool PresentLayersImpl(const FlutterLayer** layers, size_t count);

  /// Composite one platform-view layer via its ICompositorSurface (texture
  /// route), applying its mutation stack. Shared by the swapchain and dma-buf
  /// present paths. Returns the surface's OnPresent result, or true, with a
  /// warning, when no compositor surface is registered for the view.
  bool PresentPlatformView(const FlutterLayer* layer);

#if BUILD_COMPOSITOR
  /// Composite a Vulkan platform view into the dma-buf slot: if the layer's
  /// ICompositorSurface exposes a VkImage (rendered on this device), transition
  /// it to a transfer source and blit it into @p dst at the layer's rect. No-op
  /// for GL / subsurface platform views. Records into @p cmd (already open).
  /// What falls outside @p dst, @p extent in size, is left out.
  /// (Overwrite fallback used when the alpha-blend compositor is unavailable.)
  void BlitPlatformViewVulkan(VkCommandBuffer cmd,
                              const FlutterLayer* layer,
                              VkImage dst,
                              const VkExtent2D& extent);

  /// Composite the layer stack into @p target_view with src-over alpha blending
  /// via layer_compositor_ (a render pass): each backing store and Vulkan
  /// platform view is sampled and blended in z-order, so a transparent Flutter
  /// overlay over a platform view keeps the view instead of overwriting it to
  /// black. The render pass clears then leaves the target in GENERAL (the
  /// caller transitions from there). Shared by the dma-buf present path (target
  /// = the dma-buf slot's view) and the WSI path (target = a swapchain image
  /// view).
  /// @p frame drives layer_compositor_'s per-frame resource recycling. Returns
  /// the per-view OnPresent success.
  // @p comp draws into @p target_view; platform-view frames are noted in
  // @p tracker. @p primary: view 0's present, whose surface paces the
  // producers' latch.
  bool CompositeLayersBlend(VkCommandBuffer cmd,
                            const FlutterLayer** layers,
                            size_t count,
                            VkImageView target_view,
                            uint32_t width,
                            uint32_t height,
                            uint64_t frame,
                            wl_vulkan::LayerCompositor& comp,
                            PresentationTracker& tracker,
                            bool primary);

  /// Explicit-sync acquire: a platform-view producer may hand over a sync_file
  /// that signals when its render/copy completed. Import it into a binary
  /// semaphore and stash it in frame_acquire_waits_ so the frame's queue submit
  /// waits on it before sampling the view (no reliance on the producer having
  /// CPU-stalled). No-op when the surface has no acquire fence.
  void CollectAcquireWait(ICompositorSurface* surface, size_t layer = 0);
  /// Destroy imported acquire semaphores whose frame has completed.
  void ReapAcquireWaits();

  /// After the frame submit that signaled release_sem_, export it as a release
  /// fence (sync_file); -1 on failure. Called under queue_mutex_, before
  /// another submit can reach the queue: on a shared queue, some validation
  /// layers lose the export's implicit wait when one lands in between, and
  /// report the next frame's signal as a second signal without a wait.
  /// Validation workaround only; exporting after the unlock is valid. VVL bug
  /// KhronosGroup/Vulkan-ValidationLayers#11493, fixed by #11552 there
  /// (2026-01, after 1.4.328).
  int ExportReleaseFence();
  /// Hand each platform view composited this frame its own dup of release_fd
  /// (-1 if none), so the producer/host can wait it before reusing or freeing
  /// the buffer. Takes ownership of release_fd.
  void PublishReleaseFences(int release_fd);

  // Acquire semaphores imported for the frame currently being recorded; the
  // queue submit waits on them, then they move to acquire_wait_retire_.
  std::vector<VkSemaphore> frame_acquire_waits_;
  uint64_t acquire_wait_seq_{0};
  std::vector<std::pair<uint64_t, VkSemaphore>> acquire_wait_retire_;
  // Platform-view surfaces composited this frame; each gets a release fence.
  std::vector<ICompositorSurface*> frame_pv_surfaces_;
  // Signaled by any frame that sampled a platform view, exported per-frame as
  // release sync_files. Created lazily as SYNC_FD-exportable; null if the
  // device can't export (then no release fences are published).
  VkSemaphore release_sem_{VK_NULL_HANDLE};
  bool release_sem_failed_{false};

  /// Run deferred-destroy callbacks whose frame margin has elapsed. Called at
  /// the top of each present, so no frame is recording and prior frames' fences
  /// have been waited — safe to free imports a disposed view handed over.
  void ReapDeferredDestroys();
  std::mutex deferred_destroy_mu_;
  uint64_t deferred_epoch_{
      0};  // present count; guarded by deferred_destroy_mu_
  std::vector<std::pair<uint64_t, std::function<void()>>> deferred_destroys_;
#endif

  /// Record + submit a layout transition on a one-shot command buffer.
  void TransitionLayout(VkImage image,
                        VkImageLayout from,
                        VkImageLayout to,
                        VkPipelineStageFlags src_stage,
                        VkPipelineStageFlags dst_stage) const;

  /// Blit @p src onto the given swapchain image, then transition the
  /// swapchain image into PRESENT_SRC_KHR. The command buffer is submitted
  /// and waited on the queue.
  ///
  /// @p dst is @p extent in size. A frame can be larger, made before a resize
  /// or where the driver does not let the image grow: the part outside is left
  /// out.
  static void BlitStoreToSwapchain(VkCommandBuffer cmd,
                                   VulkanBackingStore& src,
                                   VkImage dst,
                                   const VkExtent2D& extent,
                                   int32_t dst_x,
                                   int32_t dst_y,
                                   int32_t dst_w,
                                   int32_t dst_h);

  /// Per-frame pipelining state for compositor mode. We keep one slot per
  /// swapchain image; the slot owns its command buffer and the sync
  /// primitives that gate its reuse. The CPU only waits when about to
  /// reuse a slot — never on the queue at large.
  struct FrameSlot {
    VkCommandBuffer cmd_buffer{VK_NULL_HANDLE};
    VkFence in_flight{VK_NULL_HANDLE};
    VkSemaphore image_available{VK_NULL_HANDLE};
  };

  // Dedicated pool with VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT so
  // each slot's cmd buffer can be re-recorded each frame without resetting
  // the whole pool.
  VkCommandPool m_compositor_cmd_pool_{VK_NULL_HANDLE};
  std::vector<FrameSlot> m_compositor_slots_;
  // render_finished is the present-wait semaphore. It must be indexed by
  // swapchain image, NOT by frame slot: a present can't reuse the semaphore
  // until that present completes, which the WSI tracks per image. Indexing it
  // per slot let a slot reuse its semaphore while a prior present on the same
  // image was still pending (VUID-vkQueuePresentKHR-pWaitSemaphores-03268 /
  // MissingAcquireWait).
  std::vector<VkSemaphore> m_compositor_render_finished_;
  size_t m_compositor_current_frame_{0};

  // --- Zero-copy dma-buf present path (bypasses the WSI swapchain) ----------
  // The engine's composited frame is blitted into a modifier-tiled dma-buf
  // image the compositor imports as a wl_buffer and can promote to a hardware
  // plane, committed directly on the wl_surface instead of vkQueuePresentKHR.
  // Gated on the compositor advertising a usable modifier AND IVI_VK_DMABUF;
  // off by default (the swapchain path stays the default until this proves
  // out).
  struct DmabufSlot {
    std::unique_ptr<wl_vulkan::DmabufImage> image;
    std::unique_ptr<wl_vulkan::WlDmabufBuffer> buffer;
    VkCommandBuffer cmd{VK_NULL_HANDLE};
    VkFence fence{VK_NULL_HANDLE};
    VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
    // Explicit-sync release point for this slot's last commit; polled to know
    // the compositor is done (replaces wl_buffer.release). 0 = never committed.
    uint64_t release_point{0};
  };
  std::vector<uint64_t> dmabuf_modifiers_;  // negotiated set, cached in Create
  VkCommandPool dmabuf_cmd_pool_{VK_NULL_HANDLE};
  std::vector<DmabufSlot> dmabuf_slots_;
  uint32_t dmabuf_ring_w_{0};
  uint32_t dmabuf_ring_h_{0};
  size_t dmabuf_frame_{0};
  // When the last dma-buf frame was committed; sets how early the next present
  // may stop waiting on its frame callback. Guarded by frame_mu_.
  std::optional<std::chrono::steady_clock::time_point> last_dmabuf_commit_;
  // Whether the compositor is done with @p slot's buffer.
  [[nodiscard]] bool SlotReleased(const DmabufSlot& slot) const;

  // Explicit sync via wp_linux_drm_syncobj: when the compositor advertises the
  // manager and the device supports timeline/external-semaphore-fd, the blit
  // submit signals an acquire timeline the compositor waits on and the slot is
  // reclaimed by polling a release timeline — replacing the per-frame CPU
  // fence. Null when unavailable; the CPU-fence path is used instead.
  std::unique_ptr<wl_vulkan::ExplicitSync> explicit_sync_;

  // Alpha-blend layer compositor for the dma-buf path. When present, the layer
  // stack is composited with src-over blending (a render pass) instead of
  // overwrite blits — required so a platform view under a transparent Flutter
  // overlay is not erased to black. Null falls back to the blit path.
  std::unique_ptr<wl_vulkan::LayerCompositor> layer_compositor_;
  // The swapchain present's layer compositor could not be built; not retried.
  bool layer_compositor_failed_{false};

  // Build (or rebuild after a resize) the ring of dma-buf image+wl_buffer
  // slots at @p w x @p h. Returns false (and clears dmabuf_present_active_) on
  // any allocation failure, so present falls back to the swapchain.
  bool InitDmabufRing(uint32_t w, uint32_t h);

  // Declare (@p opaque true) or withdraw the surface's opaque region, sized in
  // SURFACE coordinates from surface_logical_w_/h_.
  //
  // The ring's buffers are DRM_FORMAT_XRGB8888, which carries no alpha channel,
  // so this surface is opaque in fact. A wl_surface has no opaque region by
  // default, which means the compositor must assume the content is translucent:
  // it blends every frame, and the view cannot be a candidate for a hardware
  // plane. Saying so costs nothing and is what lets a compositor scan the
  // buffer out where the rest of the scene allows it.
  //
  // Deliberately scoped to this path. The WSI swapchain takes
  // VK_COMPOSITE_ALPHA_INHERIT whenever the surface offers it, which hands
  // alpha semantics to this region, and the GL backend's config carries
  // EGL_ALPHA_SIZE 8 under BUILD_EGL_TRANSPARENCY (on by default) -- neither
  // can claim opacity, so neither does.
  //
  // Region state is double-buffered: it applies on the next wl_surface.commit,
  // which the present path does every frame.
  //
  // Sized from the surface size the window reports, NOT from the ring extent:
  // the region is in surface coordinates, while the ring is in buffer pixels,
  // and a viewport destination or buffer scale maps one onto the other. At
  // scale 1 they agree; above it, sizing from the buffer over-claims by the
  // scale factor (clamped to the surface, so still truthful but pointless) and
  // below it would under-claim and forfeit the plane.
  // Withdraw the surface's opaque region. Raster thread.
  void WithdrawSurfaceOpaqueRegion();

  // Declare the surface's opaque region covering @p size, in SURFACE
  // coordinates -- not the dma-buf ring's extent, which is buffer pixels and
  // a different number on any scaled output. Returns false when @p size is
  // not yet known (the window has not declared a mapping), which a caller
  // logs rather than treats as failure. Raster thread.
  bool DeclareSurfaceOpaqueRegion(wl_vulkan::SurfaceSizeLatch::Size size);

  // |Backend| Record the surface size the window just declared and mark the
  // opaque region stale. The ring is built lazily in PresentLayersDmabuf, long
  // after the window first declares the mapping, so neither side can own this
  // alone: the window knows the coordinates, the backend knows whether the
  // content is opaque.
  //
  // Stores and flags only. This runs on the Wayland event thread
  // (OnOutputResized) and on the main thread (window construction), while the
  // surface is driven from the raster thread -- so it must not touch the
  // wl_surface itself, and the size it writes is read from that other thread.
  void SetSurfaceLogicalSize(int32_t width, int32_t height) override;

  // Re-declare the opaque region if SetSurfaceLogicalSize marked it stale.
  // Raster thread, from the present path, so every wl_surface request stays on
  // the one thread that drives the surface.
  void ReassertOpaqueRegionIfStale();
  // Composite the layers into the current slot and commit its wl_buffer on the
  // surface. Returns the present result like PresentLayersImpl.
  bool PresentLayersDmabuf(const FlutterLayer** layers, size_t count);

  /// Allocate the per-slot pool, command buffers, fences, and semaphores.
  /// Idempotent — releases prior state first, so safe to call again after
  /// swapchain recreation.
  void CompositorPipeliningInit();
  void CompositorPipeliningCleanup();

  // present_view_callback: view 0 goes through PresentLayersImpl as before;
  // an added view through PresentAddedView.
  static bool PresentView(const FlutterPresentViewInfo* info);

  // An added view's render target (#964). Its swapchain is built on the
  // raster thread at the first present after creation or a resize, and
  // presents in MAILBOX (else IMMEDIATE) so a present never waits on this
  // surface's frame callback: view 0's surface paces the engine, and a hidden
  // added view must not stall it. Backing stores are blitted in; a frame
  // with a platform view is blended through a LayerCompositor of its own
  // instead (#965).
  struct ViewTarget {
    int64_t view_id{0};
    wl_surface* window{nullptr};  // the window's surface; it outlives this
    VkSurfaceKHR surface{VK_NULL_HANDLE};
    VkSwapchainKHR swapchain{VK_NULL_HANDLE};
    VkExtent2D extent{};
    uint32_t width{0};
    uint32_t height{0};
    bool rebuild{true};
    bool warned_platform_view{false};
    std::vector<VkImage> images;
    VkCommandPool pool{VK_NULL_HANDLE};
    std::vector<FrameSlot> slots;
    std::vector<VkSemaphore> render_finished;  // per image, as for view 0
    uint64_t frame{0};
    // For blending platform views (#965): the images' format and a view of
    // each, when the surface takes color attachments, and a compositor built
    // at the first frame with a platform view in it.
    VkFormat format{VK_FORMAT_UNDEFINED};
    std::vector<VkImageView> views;
    std::unique_ptr<wl_vulkan::LayerCompositor> compositor;
    bool compositor_failed{false};
    // Platform-view producers' acquire semaphores, per slot, freed once the
    // slot's fence says the submit that waited them is done.
    std::vector<std::vector<VkSemaphore>> slot_waits;
    // Platform-view frames drawn here, reported at the present. The surface's
    // presentation feedback reports only its display's clock (#966).
    std::shared_ptr<PresentationTracker> presentation{
        std::make_shared<PresentationTracker>()};
    uint64_t presentation_serial{0};
  };
  // Held across an added view's present (raster thread) and while one is
  // created, resized or destroyed (platform thread).
  std::mutex view_targets_mu_;
  std::map<int64_t, std::unique_ptr<ViewTarget>> view_targets_;
  bool PresentAddedView(ViewTarget& target,
                        const FlutterLayer** layers,
                        size_t count);
  bool BuildViewSwapchain(ViewTarget& target);
  // Waits for the queue, then frees the swapchain and what was made for it.
  // The VkSurfaceKHR stays.
  void ReleaseViewSwapchain(ViewTarget& target);
  void DestroyViewTarget(ViewTarget& target);
  void DestroyViewTargets();
#endif

  // Refresh pacing. Each present arms a wl_surface.frame callback (fires on the
  // Display event thread at ~refresh when the surface is visible) and the next
  // present's rasterizer thread waits on it, bounded, so an occluded/unmapped
  // surface (no callbacks) degrades instead of hanging.
  //
  // The dma-buf commit is non-blocking, so this is that path's backpressure;
  // it presents anyway once the wait runs out, and a free ring slot shortens
  // the wait (see wl_vulkan::FrameWaitDeadline). The swapchain path is paced by
  // FIFO, but needs the callback for a different reason: a compositor that
  // never shows the surface never releases its buffers, and a WSI that ignores
  // the acquire timeout (Adreno's) then blocks the rasterizer for good, taking
  // engine shutdown with it. The compositor path skips the frame instead of
  // acquiring; the root-surface path, which must hand the engine an image,
  // hands it the scratch image below.
  std::mutex frame_mu_;
  std::condition_variable frame_cv_;
  // When any frame callback last fired; guarded by frame_mu_.
  std::optional<std::chrono::steady_clock::time_point> last_frame_done_;
  // One per commit not yet answered, oldest first; guarded by frame_mu_.
  // Retired on the event thread.
  std::vector<wl_callback*> frame_callbacks_;
  // wl_surface.frame done handler (Display event thread).
  static void OnFrameDone(void* data, wl_callback* cb, uint32_t time);
  // Arms the pacing callback for the commit about to be made on |surface|.
  void ArmFrameCallback(wl_surface* surface);
  // Drops the armed callback when its commit did not happen, so pacing does
  // not wait on it. The callback still fires with the next commit and retires
  // itself in OnFrameDone.
  void DisarmFrameCallback();
  // Waits, bounded, until a swapchain frame may start; see
  // wl_vulkan::MayStartFrame. False if the compositor did not answer.
  bool WaitFrameReady();
  // Whether the compositor still answers commits: no callback outstanding, or
  // one fired within the last second. False when it is not showing the
  // surface.
  bool CompositorAnswering();

  // Whether frames may start over unanswered commits (WsiQueuesFrames). The
  // third commit and the catch-up below need it too. Set with the device.
  bool early_frames_{false};
  [[nodiscard]] bool CanStartEarly() const;

  // Whether a third commit may wait to be shown (GovernPipeline); rasterizer
  // thread only.
  FrameQueueGovernor pipeline_governor_{0};
  // Called for each frame before its commit: tries a deeper pipeline where
  // frames miss the refresh, and keeps it if they come faster.
  void GovernPipeline();

  // Root-surface path, rasterizer thread only: leaves a frame out when each
  // one waits a refresh behind the one before it although it was drawn in time
  // (LateFrameCatchUp). How long a frame took comes from a sync_file of its
  // submit, looked at a frame later; without one nothing is left out.
  LateFrameCatchUp catch_up_;
  VkSemaphore drawn_sem_{VK_NULL_HANDLE};  // SYNC_FD exportable
  bool drawn_sem_failed_{false};
  int drawn_fd_{-1};
  uint64_t draw_start_ns_{0};       // the frame being drawn
  uint64_t submitted_start_ns_{0};  // the frame drawn_fd_ is for
  // Judges the frame before. Returns the semaphore this frame's submit should
  // signal for NoteSubmitted, or null if its time is of no interest.
  VkSemaphore CatchUp();
  void NoteSubmitted();

  // Rendered into instead of a swapchain image when the root-surface path
  // gets no frame callback; PresentCallback drops that frame. Made on first
  // use, remade when the swapchain's extent or format changes.
  VkImage scratch_image_{VK_NULL_HANDLE};
  VkDeviceMemory scratch_memory_{VK_NULL_HANDLE};
  VkExtent2D scratch_extent_{};
  VkFormat scratch_format_{VK_FORMAT_UNDEFINED};
  bool scratch_frame_{false};  // rasterizer thread only
  // Makes the scratch image match the swapchain. False when it cannot.
  bool EnsureScratchImage();
  void DestroyScratchImage();

  // Per-frame cadence profile (IVI_VK_PROFILE=1). Inter-present interval
  // is sampled on CLOCK_MONOTONIC immediately after each successful
  // vkQueuePresentKHR on the rasterizer thread. When the vsync_callback
  // path is engaged (wp_presentation_ != nullptr && clock_compatible_),
  // on_feedback_presented / on_feedback_discarded additionally accumulate
  // flags_or and discarded_frames — matching the wayland_egl FrameProfile
  // exactly so the histograms are directly comparable.
  //
  // Multiple writers (rasterizer for intervals; Display event_thread_ for
  // flags_or / discarded_frames) update *disjoint* fields. The bucketing
  // arithmetic itself is single-writer (rasterizer only).
  struct FrameProfile {
    uint64_t last_present_ns{0};
    uint64_t interval_sum_ns{0};
    uint64_t interval_max_ns{0};
    uint32_t presented_frames{0};
    uint32_t present_failures{0};  // vkQueuePresentKHR != VK_SUCCESS
    uint32_t bucket_60hz{0};       // ≤17ms
    uint32_t bucket_30hz{0};       // 18-33ms
    uint32_t bucket_20hz{0};       // 34-50ms
    uint32_t bucket_slow{0};       // 51-100ms
    uint32_t bucket_idle{0};       // >100ms
    // Populated by on_feedback_presented / on_feedback_discarded when
    // wp_presentation_feedback is wired (vsync_callback engaged).
    // Always zero when the wall-clock fallback is in use.
    uint32_t discarded_frames{0};
    uint32_t flags_or{0};
    // beginFrame-to-present latency: time from the frame_start_time we
    // handed Flutter via OnVsync to the next vkQueuePresentKHR return.
    // Only meaningful when vsync_callback is wired (otherwise
    // last_begin_frame_ns_ is never set and these stay 0).
    uint64_t pipeline_latency_sum_ns{0};
    uint64_t pipeline_latency_max_ns{0};
    uint32_t pipeline_latency_samples{0};
  };
  FrameProfile profile_{};
  FrameProfile session_totals_{};

  // Called from both present paths after vkQueuePresentKHR returns.
  // No-op when IVI_VK_PROFILE is unset. Mutates profile_/session_totals_
  // without locks because the rasterizer thread is the only writer.
  void ProfilePresent(bool ok);

#if BUILD_HUD
  // Dear ImGui debug overlay drawn over the composited frame. Created lazily on
  // the first present when IVI_HUD is set; toggled open/closed by ToggleHud
  // from the shell input path. All HUD Vulkan work (create/record) runs on the
  // raster thread inside the present command buffer.
  std::unique_ptr<ihs::hud::VulkanHud> hud_;
  bool hud_enabled_{false};      // IVI_HUD present (checked once)
  bool hud_checked_{false};      // env probed
  bool hud_init_failed_{false};  // create failed; don't retry
  // Rolling present-interval window for the HUD's fps/frame stats, independent
  // of IVI_VK_PROFILE. Written on the raster thread only.
  uint64_t hud_last_present_ns_{0};
  std::array<float, 60> hud_interval_ms_{};
  uint32_t hud_interval_head_{0};
  uint32_t hud_interval_count_{0};

  // Lazily create hud_ (no-op if disabled/already tried). Records the HUD over
  // @view (@w x @h) into @cmd, emitting a barrier from @old_layout to GENERAL
  // first if needed; returns true if it drew (image is then in GENERAL, so the
  // caller must transition to PRESENT_SRC from GENERAL). Returns false when the
  // HUD is inactive and the caller should transition from @old_layout as usual.
  bool MaybeRenderHud(VkCommandBuffer cmd,
                      VkImage image,
                      VkImageView view,
                      uint32_t w,
                      uint32_t h,
                      VkImageLayout old_layout,
                      const FlutterLayer** layers,
                      size_t count);
#endif  // BUILD_HUD

  // wp_presentation vsync now lives in the Display-owned WaylandVsyncProvider;
  // the backend forwards to it. Same pattern as WaylandEglBackend. The
  // engine/runner are re-passed to the provider via SetEngine when both known.
  ivi::WaylandVsyncProvider* vsync_{nullptr};
  FLUTTER_API_SYMBOL(FlutterEngine) engine_handle_ { nullptr };
  TaskRunner* platform_task_runner_{nullptr};

  // Owning Display, kept so CreateSurface can bind the v4 dma-buf feedback
  // (the compositor's scanout-capable modifiers + main device) for the
  // zero-copy present path, independent of Mesa's own WSI dmabuf bind.
  Display* shell_display_{nullptr};
  std::unique_ptr<wl::DmabufFeedback<WaylandVulkanBackend>> dmabuf_feedback_;
  mutable std::mutex fb_mu_;
  wl::FeedbackSnapshot fb_snapshot_;  // guarded by fb_mu_

 public:
  // Fired by the dma-buf feedback helper on every `done`; records the snapshot
  // and logs the scanout-capable modifiers the direct present path can use.
  void OnDmabufFeedback(const wl::FeedbackSnapshot& snap);

 private:
  // frame_start_time most recently handed to FlutterEngineOnVsync.
  // Updated atomically by the OnVsync-posting paths (PostOnVsync's
  // lambda and on_feedback_presented's inline post). Read by
  // ProfilePresent on the rasterizer thread to compute beginFrame-to-
  // present latency. Stays 0 when vsync_callback isn't wired, in which
  // case ProfilePresent skips the latency math.
  //
  // mutable because PostOnVsync is const (mirrors EGL signature) but
  // needs to record the timestamp it hands to the engine.
  mutable std::atomic<uint64_t> last_begin_frame_ns_{0};

  // wl_surface stashed in CreateSurface so wp_presentation_feedback()
  // has a target without re-deriving from VkSurfaceKHR (Vulkan stores
  // the wl_surface internally but doesn't expose it back).
  std::atomic<struct wl_surface*> wl_surface_{nullptr};

  static void VsyncTrampoline(void* user_data, intptr_t baton);
  void SetVsyncBaton(FLUTTER_API_SYMBOL(FlutterEngine) engine, intptr_t baton);

  // Per-commit feedback request — called from BOTH present paths BEFORE the
  // vkQueuePresentKHR that mints the wl_surface.commit the feedback binds to.
  // Delegates to the provider.
  // Returns the serial the commit's presented event reports, or 0 when no
  // feedback was requested.
  uint64_t RequestPresentationFeedback();

  // Platform-view frames on their way to the screen, reported through each
  // view's presentation sink when the host presents the commit that carries
  // them (or at the commit, when the host has no wp_presentation).
  std::shared_ptr<PresentationTracker> presentation_{
      std::make_shared<PresentationTracker>()};
  uint64_t presentation_fallback_serial_{0};
  // The frame was committed (or not, @p committed false) under feedback
  // @p serial.
  void FinishPresentation(uint64_t serial, bool committed);
  // A swapchain acquire that returned no image: counted, and logged now and
  // then. Raster thread only.
  void NoteAcquireFailure(VkResult result);
  uint64_t acquire_failures_{0};
};
