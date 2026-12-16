/*
 * Copyright 2022 Toyota Connected North America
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

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "config/common.h"
#include "configuration/configuration.h"
#include "profiling/motion_to_photon.h"

#include <flutter_texture_registrar.h>
#include <shell/platform/embedder/embedder.h>

#if BUILD_COMPOSITOR
#include "view/compositor_surface_interface.h"
#endif

#if BUILD_HUD
#include "backend/hud/ihud.h"
#endif

class Engine;
class TaskRunner;
namespace ivi {
class IVsyncProvider;
}  // namespace ivi
class IDisplay;

// Carries an EGL context handle set that lets a plugin create its own EGL
// context sharing GL objects with the embedder's raster context. All handles
// are |void*| so the public embedder header can avoid a hard EGL include;
// callers cast them back to the matching EGL types.
struct BackendEglContext {
  void* display;        // EGLDisplay
  void* config;         // EGLConfig
  void* share_context;  // EGLContext suitable as share_context for a
                        // plugin-owned context that uploads GL objects
                        // visible on the raster thread.
  void* gbm_device;     // struct gbm_device* on a gbm/DRM backend (NULL on a
                        // Wayland EGL backend). Lets a platform view allocate a
                        // scanout-capable buffer it can export as a dma-buf.
};

// Carries the Vulkan handle set a plugin needs to render into a VkImage using
// the SAME device Flutter renders with (so a platform view's output is a
// first-class Vulkan resource the compositor can later import — no second
// device, no cross-API copy). All handles are |void*| so the public embedder
// header avoids a hard Vulkan include; callers cast them back to the matching
// Vk types. Only Vulkan-based backends override GetVulkanContext.
struct BackendVulkanContext {
  void* instance;         // VkInstance
  void* physical_device;  // VkPhysicalDevice
  void* device;           // VkDevice
  void* queue;            // VkQueue (externally synchronized — see note below)
  uint32_t queue_family_index;
  void* get_instance_proc_addr;  // PFN_vkGetInstanceProcAddr (shared loader)
  // The device extensions the backend enabled, so a plugin can gate optional
  // paths (e.g. sync_file semaphore export for explicit-sync acquire) on what
  // the shared device actually supports. Backed by backend-owned storage that
  // outlives the context; null/0 when the backend does not report them.
  const char* const* device_extensions;
  size_t device_extension_count;
  // The Vulkan version usable on @device: the lower of what the instance asked
  // for and what the physical device supports. 0 when not reported.
  uint32_t api_version;
  // The instance extensions the backend enabled, backend-owned like
  // @device_extensions; null/0 when not reported.
  const char* const* instance_extensions;
  size_t instance_extension_count;
  // True when @device was created with the samplerYcbcrConversion feature,
  // which sampling a multi-planar YCbCr image (e.g. NV12) requires.
  bool sampler_ycbcr_conversion;
};

// The unified display-target interface: a Backend owns surface lifecycle, the
// Flutter renderer/compositor config, and vsync for one presentation target
// (Wayland compositor, DRM-KMS, software dumb buffer). One factory
// (Backend::Create) builds the right concrete backend per FlutterView, and each
// instance is isolated so heterogeneous backends can run concurrently. The
// concrete implementations are the *Backend classes (WaylandEglBackend,
// DrmBackend, SoftwareBackend, ...). Distinct from the Wayland
// compositor-protocol shells in wayland/shell/ (the --shell option).
class Backend {
 public:
  Backend() = default;
  virtual ~Backend() = default;

  Backend(const Backend&) = delete;
  const Backend& operator=(const Backend&) = delete;

#if BUILD_HUD
  // Debug-HUD appearance/layout + whether config enabled it, translated from
  // the view's [hud] table (see register_backends). The concrete backend
  // applies hud_config_ to its HUD and treats hud_config_enable_ as an enable
  // source in addition to the IVI_HUD env var. Set once, before the first
  // present.
  void SetHudConfig(const ihs::hud::HudConfig& config, bool enable) {
    hud_config_ = config;
    hud_config_enable_ = enable;
  }
#endif

  /**
   * @brief The single factory for a per-view Backend. Selects the concrete
   * implementation (Wayland-EGL/-Vulkan, DRM-KMS-EGL/-Vulkan, software)
   * from the compiled-in backends + @p config, constructs an isolated
   * instance, and performs any backend-specific post-creation wiring (e.g. DRM
   * cursor/viewport). Replaces the #if/#elif chain that used to live inline in
   * FlutterView. Calls exit() on a hard backend-init failure. Defined in
   * backend/shell_factory.cc.
   */
  [[nodiscard]] static std::shared_ptr<Backend> Create(
      const Configuration::Config& config,
      const std::shared_ptr<IDisplay>& display);

  /**
   * @brief Execute the callback function for window resizing
   * @param[in] index Set Application ID
   * @param[in] flutter_engine Pointer to Flutter engine
   * @param[in] width Set window width
   * @param[in] height Set window height
   * @return void
   * @relation
   * flutter, wayland
   */
  virtual void Resize(size_t index,
                      Engine* flutter_engine,
                      int32_t width,
                      int32_t height) = 0;

  /**
   * @brief Execute the callback function for surface creating
   * @param[in] index Set Application ID
   * @param[in] surface Pointer to surface
   * @param[in] width Set surface width
   * @param[in] height Set surface height
   * @return void
   * @relation
   * wayland, (flutter)
   */
  virtual void CreateSurface(size_t index,
                             struct wl_surface* surface,
                             int32_t width,
                             int32_t height) = 0;

  /**
   * @brief A render target for added view @p view_id on its own surface: one
   *        engine presenting a view per wl_surface (#963). View 0 keeps
   *        CreateSurface.
   * @return false when the backend cannot present more than one view, which
   *         is the default; the caller then leaves the view out.
   */
  virtual bool CreateViewSurface(int64_t /*view_id*/,
                                 struct wl_surface* /*surface*/,
                                 int32_t /*width*/,
                                 int32_t /*height*/) {
    return false;
  }

  /**
   * @brief Resize added view @p view_id's render target, in buffer pixels.
   *        The caller sends the engine the view's metrics.
   */
  virtual void ResizeView(int64_t /*view_id*/,
                          int32_t /*width*/,
                          int32_t /*height*/) {}

  /**
   * @brief Release added view @p view_id's render target. The engine must
   *        not present the view again; remove it from the engine first.
   */
  virtual void DestroyViewSurface(int64_t /*view_id*/) {}

  virtual bool TextureMakeCurrent() = 0;

  virtual bool TextureClearCurrent() = 0;

  /**
   * @brief Whether the engine this backend configures can sample an external
   *        texture at all.
   *
   * True for every OpenGL and Vulkan backend, each of which hands the engine
   * an external-texture callback. False for a backend whose renderer has
   * none, where a texture registers and is never drawn; the texture registrar
   * is not offered to registrar-less libraries there
   * (ihs_pv_texture_registrar).
   */
  [[nodiscard]] virtual bool SamplesExternalTextures() const { return true; }

  /**
   * @brief Fill |out| with EGL handles usable as a |share_context| for a
   *        plugin-created EGL context. Only EGL-based backends override this;
   *        the default returns false.
   */
  virtual bool GetEglContext(BackendEglContext* /* out */) const {
    return false;
  }

  /**
   * @brief Fill |out| with the backend's Vulkan handles so a plugin can render
   *        a platform view into a VkImage on the SAME device Flutter uses. Only
   *        Vulkan-based backends override this; the default returns false (the
   *        plugin then falls back to its GL path or declines).
   *
   * The queue is the backend's single graphics/present queue and is externally
   * synchronized: a plugin submitting on it must serialize with the embedder
   * (the wayland_vulkan backend routes engine submissions through a shared
   * mutex via QueueInterposer — a plugin should submit from the raster thread
   * inside OnPresent and wait its own fence, not hold work across frames).
   */
  virtual bool GetVulkanContext(BackendVulkanContext* /* out */) const {
    return false;
  }

  /**
   * @brief The dev_t of the KMS device this backend scans out on, or 0 when it
   *        drives none (Wayland, headless).
   *
   * The platform-view host falls back to this device's render node when
   * neither the Vulkan nor the EGL context can name the GPU's: a producer
   * then allocates on the device the shell displays on, as weston does.
   */
  [[nodiscard]] virtual uint64_t GetKmsDevice() const { return 0; }

  /**
   * @brief The dev_t of the device a Wayland compositor prefers buffers on
   *        (linux-dmabuf feedback's main_device, v4+), or 0 when it has not
   *        said or this backend is not a Wayland client.
   *
   * The platform-view host's next fallback after GetKmsDevice, for a Wayland
   * backend whose context cannot name its GPU.
   */
  [[nodiscard]] virtual uint64_t GetCompositorDevice() const { return 0; }

  /**
   * @brief How long before each vblank this backend takes platform views'
   *        newest frames for the next refresh, or 0 when it cannot say.
   *
   * Reported to producers as IhsPvCapabilities::latch_lead_ns. The DRM
   * backends composite at a repaint window before the vblank. The Wayland
   * backends sample the views when they composite the window's frame, and
   * report how long before the vblank that is (WaylandVsyncProvider). Headless
   * reports 0.
   */
  [[nodiscard]] virtual uint32_t PlatformViewLatchLeadNs() const { return 0; }

  /**
   * @brief How long platform views' frames take from being taken to being
   *        shown, as measured from the host's presentation feedback, or 0
   *        when this backend cannot say.
   *
   * Reported to producers as IhsPvCapabilities::latch_to_display_ns. The
   * Wayland backends measure it: the latch lead aims at the next vblank, and
   * a nested compositor may show the window's frame a refresh after that.
   */
  [[nodiscard]] virtual uint32_t PlatformViewLatchToDisplayNs() const {
    return 0;
  }

  /**
   * @brief Replace |*modifier| with one a plane can actually scan out for
   *        |fourcc|, when the negotiated one cannot be.
   *
   * A DRM_PLANE grant is read by the display controller, but the modifier is
   * negotiated against what the shell can *import*, and on a tiler those are
   * different sets: V3D samples BROADCOM_UIF and not LINEAR, vc4 scans out
   * LINEAR and not UIF. A producer handed the import-side answer for a scanout
   * grant cannot allocate the buffer at all, so it never starts and the view
   * stays dark (#642; fluorite#576 backstops it producer-side).
   *
   * Only the backend knows what its planes take, so the grant asks here rather
   * than have the plugin re-derive it across the ABI. Returns true when
   * |*modifier| was changed. The default has no planes and no opinion.
   */
  [[nodiscard]] virtual bool ReconcileScanoutModifier(
      uint32_t /* fourcc */,
      uint64_t* /* modifier */) const {
    return false;
  }

  // Run @fn at a point where no compositor frame is recording or in flight —
  // the top of a later present, after prior frame fences. A platform-view host
  // uses this to free an imported image on dispose without racing the raster
  // thread that may be mid-record binding it. Default: run now (no compositor).
  virtual void ScheduleDeferredDestroy(std::function<void()> fn) {
    if (fn) {
      fn();
    }
  }

  /**
   * @brief Get an empty FlutterRendererConfig
   * @return FlutterRendererConfig
   * @retval Pointer to FlutterRendererConfig
   * @relation
   * internal
   */
  virtual FlutterRendererConfig GetRenderConfig() = 0;

  /**
   * @brief Get an empty FlutterCompositor
   * @return FlutterCompositor
   * @retval Pointer to FlutterCompositor
   * @relation
   * internal
   */
  virtual FlutterCompositor GetCompositorConfig() = 0;

  /**
   * @brief Per-backend FlutterVsyncCallback.
   *
   * Returning nullptr (the default) leaves @c FlutterProjectArgs.vsync_callback
   * unset and Flutter falls back to its internal wall-clock scheduler.
   * Backends that can deliver vblank-locked OnVsync events override this and
   * return a function pointer; the engine only wires it into the embedder
   * args when non-null. The @c user_data the callback receives is the
   * @c FlutterDesktopEngineState* passed to @c FlutterEngineRun.
   *
   * Implementations MUST marshal @c FlutterEngineOnVsync calls onto the
   * platform task runner — Flutter enforces that constraint and returns
   * @c kInternalInconsistency otherwise.
   */
  virtual VsyncCallback GetVsyncCallback() const { return nullptr; }

  /**
   * @brief The scanout refresh period this backend paces frames to, in
   * nanoseconds, or 0 when it drives no display of its own.
   *
   * A backend that owns a display already has to be right about this number --
   * it is what the vsync source hands the engine as frame_target_time -- so the
   * refresh rate reported to Flutter is derived from it rather than tracked
   * separately. The two disagreeing is #732: the engine was paced at the
   * connector's real rate while PlatformDispatcher.displays[] said 60.
   *
   * Wayland and headless inherit 0, and the view falls back to the display's
   * own figure. On Wayland that fallback is the right answer rather than a
   * gap: it is the wl_output refresh the compositor advertises, per output.
   * It is deliberately not WaylandVsyncProvider::RefreshPeriodNs(), which
   * those backends do own but which reads 0 until the first presented event.
   * Headless drives no scanout and keeps the synthetic 60.
   */
  [[nodiscard]] virtual uint32_t RefreshPeriodNs() const { return 0; }

  /**
   * @brief The connector this backend drives was reconfigured; re-resolve.
   *
   * Returns true when the backend adopted a change, so the caller can skip
   * re-reporting display metadata that has not moved. The default does
   * nothing and returns false, for backends with no mode of their own.
   *
   * A refresh-only change is adopted in place. A different extent is adopted
   * too on the GL DRM backend, but only once the thread that draws into the
   * scanout surfaces can rebuild them, so the return says "acting on it"
   * rather than "done" (#765). Backends with no path for it still refuse.
   *
   * A backend that reports PhysicalSize() re-reads it here too, and returns
   * true when it changed even if the mode did not, so a view resolving its
   * pixel ratio from [view] reference_dpi can resolve it again.
   */
  virtual bool OnOutputReconfigured() { return false; }

  /**
   * @brief RefreshPeriodNs() as a rate in Hz, or 0.0 when it is unknown.
   *
   * Not virtual: one conversion, so no backend can report a rate that
   * disagrees with the period it paces to.
   */
  [[nodiscard]] double RefreshRateHz() const {
    const uint32_t period_ns = RefreshPeriodNs();
    return period_ns > 0 ? 1e9 / static_cast<double>(period_ns) : 0.0;
  }

  /**
   * @brief The output this backend is presenting on, when it knows.
   *
   * The name a view is bound to and the name its config asked for are not the
   * same thing: a backend may fall back to its own pick when no [view.output]
   * constraint resolves, so re-running the resolver answers "what was
   * requested", not "what are we on". Only the backend that programmed the
   * output knows the latter, which is what a hotplug listener has to diff
   * against to tell a rebind from a no-op.
   *
   * @return the output name, in the same form @c OutputInfo::name carries
   *         (e.g. "DSI-1"); nullopt when the backend does not track one,
   *         which is the default and not an error.
   */
  [[nodiscard]] virtual std::optional<std::string> BoundOutputName() const {
    return std::nullopt;
  }

  /// The bound output's size: its mode in pixels and its physical size in
  /// millimeters, as the output reports it.
  struct PhysicalOutputSize {
    uint32_t width_px;
    uint32_t height_px;
    uint32_t width_mm;
    uint32_t height_mm;
  };

  /**
   * @brief Physical size of the output this backend drives.
   *
   * Used for [view] reference_dpi (the pixel ratio from the panel's pixel
   * density).  nullopt when the backend does not know it, which is the
   * default.  A backend that does report it passes the output's figures on
   * as they are, 0 mm included; whether they are usable is decided by
   * homescreen::OutputDensityDpi.
   */
  [[nodiscard]] virtual std::optional<PhysicalOutputSize> PhysicalSize() const {
    return std::nullopt;
  }

  /// An output this backend drives as a view of its own, besides view 0
  /// (#265, #968): what FlutterView needs to FlutterEngineAddView it.
  struct ViewOutputSpec {
    int64_t view_id;
    uint32_t width;
    uint32_t height;
    // The mode and the connector's physical size, for the view's pixel
    // ratio; 0 mm when the connector reports none.
    PhysicalOutputSize physical{};
    // The mode's refresh, for the view's display.
    double refresh_hz{0.0};
    // The connector, for ihs/platform getOutput.
    std::string output_name{};
  };

  /// The additional outputs, view 1 first. Empty by default: one view.
  [[nodiscard]] virtual std::vector<ViewOutputSpec> AdditionalViews() const {
    return {};
  }

  /**
   * @brief An additional output's connector was reconfigured.
   *
   * Re-pick its mode the way it was picked at start-up and, when it differs
   * from the one being driven, adopt it at that output's next present.
   * Returns the view's geometry at the new mode, which the caller re-sends as
   * that view's window metrics; nullopt when @p connector_name is not an
   * additional output of this backend or its mode did not change (#856).
   * @p device is the card the connector is on, empty for this backend's own:
   * connector names repeat across cards. Platform thread.
   */
  virtual std::optional<ViewOutputSpec> OnAdditionalOutputReconfigured(
      std::string_view /*connector_name*/,
      std::string_view /*device*/) {
    return std::nullopt;
  }

  /**
   * @brief An additional output's connector went away (#1009).
   *
   * Stop presenting to it: its view's frames are dropped from here on, and
   * the output keeps its CRTC and buffers for the connector's return. Returns
   * the view it showed; nullopt when @p connector_name is not an additional
   * output of this backend, or it was already parked. @p device as for
   * OnAdditionalOutputReconfigured. Platform thread.
   */
  virtual std::optional<int64_t> OnAdditionalOutputRemoved(
      std::string_view /*connector_name*/,
      std::string_view /*device*/) {
    return std::nullopt;
  }

  /**
   * @brief A parked additional output's connector is back (#1009).
   *
   * Present to it again from the next frame, with a full modeset at the
   * connector's mode, picked as a reconfigure picks it. Returns the view's
   * geometry; nullopt when @p connector_name is not a parked additional
   * output of this backend, or it is not connected yet. Platform thread.
   */
  virtual std::optional<ViewOutputSpec> OnAdditionalOutputReturned(
      std::string_view /*connector_name*/,
      std::string_view /*device*/) {
    return std::nullopt;
  }

  /**
   * @brief Hand the running FlutterEngine handle to the backend.
   *
   * Backends that wire @c FlutterEngineOnVsync (or otherwise need the
   * engine handle from outside an engine-supplied callback) override this
   * to stash the handle atomically. Default is a no-op; backends without
   * vsync_callback or session lifecycle hooks don't need it. Called from
   * FlutterView once @c FlutterEngineRun returns successfully.
   */
  virtual void SetEngineHandle(FLUTTER_API_SYMBOL(FlutterEngine) /*engine*/) {}

  /**
   * @brief Hand the platform task runner to the backend.
   *
   * Used by backends that must marshal @c FlutterEngineOnVsync (or other
   * engine APIs) onto the FlutterEngineRun thread. Default is a no-op.
   * Called from FlutterView from the same post-Engine::Run hook that
   * installs the engine handle. Backends that drive an event-source fd
   * (e.g. DRM page-flip, Wayland display) may use this hook to start an
   * asio @c async_wait on the runner's io_context.
   */
  virtual void SetPlatformTaskRunner(TaskRunner* /*runner*/) {}

  /**
   * @brief The surface's size in SURFACE coordinates, as just declared to the
   *        compositor.
   *
   * Distinct from the buffer size a backend allocates to: a viewport
   * destination or a buffer scale maps one onto the other, so the two differ
   * on any scaled output. A backend that speaks to the compositor in surface
   * coordinates -- wl_surface.set_opaque_region is the one that does -- needs
   * this rather than its own buffer extent. Called by the window from the
   * single place that declares the mapping, so the two cannot disagree.
   *
   * The default ignores it; only a backend with such a declaration overrides.
   */
  virtual void SetSurfaceLogicalSize(int32_t /*width*/, int32_t /*height*/) {}

  /**
   * @brief Tear down any vsync/event-loop monitor the backend started.
   *
   * Called from @c FlutterView::~FlutterView before the engine destructs
   * so the backend has a chance to cancel outstanding async work that
   * could otherwise outlive the engine handle. Default is a no-op.
   */
  virtual void StopVsyncMonitor() {}

  /**
   * @brief Park (true) or unpark (false) frame production.
   *
   * Parking withholds the vsync baton: Flutter asked for a frame and gets no
   * answer, so it builds none and the UI thread, rasterizer, GPU and scanout
   * all go quiet. Unlike StopVsyncMonitor -- which tears the source down and
   * cannot be undone -- this is reversible and keeps the engine warm, which is
   * what a view whose display was unplugged needs.
   *
   * Default is a no-op, for backends that drive no vsync source of their own.
   */
  virtual void SetVsyncParked(bool /*parked*/) {}

  /**
   * @brief Release the backend's GPU / windowing-system resources (render
   * surface, native window, GL contexts, display connection).
   *
   * Called from @c FlutterView::~FlutterView @e after the engine has been
   * stopped and all its threads joined, but while the window/display members
   * are still alive. Tearing these down before the rasterizer thread is
   * joined races that thread on the GL context (driver heap corruption);
   * tearing them down after the window member is destroyed is a use-after-free
   * on the native surface. This hook is the one safe point between the two.
   * Must be idempotent. Default is a no-op.
   */
  virtual void ReleaseRenderSurfaces() {}

#if BUILD_COMPOSITOR
  /**
   * @brief Register a platform-view compositor surface.
   *
   * Default is a no-op; only compositor-capable backends override. Must be
   * paired with @c UnregisterCompositorSurface.
   */
  virtual void RegisterCompositorSurface(
      FlutterPlatformViewIdentifier /*id*/,
      std::shared_ptr<ICompositorSurface> /*surface*/) {}

  virtual void UnregisterCompositorSurface(
      FlutterPlatformViewIdentifier /*id*/) {}

  /**
   * @brief Notify a registered surface that its Dart-side widget resized.
   *
   * Looks up the identifier; no-op if unregistered.
   */
  virtual void ResizeCompositorSurface(FlutterPlatformViewIdentifier /*id*/,
                                       int32_t /*width*/,
                                       int32_t /*height*/) {}
#endif

  /**
   * @brief The motion-to-photon profiler for this backend, or nullptr when it
   * is not profiling.
   *
   * The DRM/KMS backends own an instance and opt in via InitMotionToPhoton()
   * (enabled by IVI_M2P_PROFILE); they feed RecordPresent from the page-flip
   * path and the input seat feeds RecordInput, both marshaled onto the platform
   * task runner. The Wayland backends never opt in — their profiler lives on
   * Display — so this returns nullptr for them.
   */
  [[nodiscard]] profiling::MotionToPhoton* GetMotionToPhoton() {
    return m2p_enabled_ ? &m2p_ : nullptr;
  }

  /**
   * @brief The vsync provider that hands this backend's engine its frames,
   *        or null when none does (the headless backends).
   *
   * What ihs_pv_flutter_frame_clock reports is published by it. Owned by the
   * backend and valid for the backend's lifetime.
   */
  [[nodiscard]] virtual ivi::IVsyncProvider* FrameClockSource() {
    return nullptr;
  }

  /**
   * @brief Record the device pixel ratio of the view about to be presented.
   *
   * Engine's present wrapper calls this on the raster thread before each
   * present, after it has scaled the frame's platform view layers to their
   * drawn size (see view/platform_view_geometry.h). Zero when unknown.
   */
  void SetPresentPixelRatio(const double pixel_ratio) {
    present_pixel_ratio_.store(pixel_ratio, std::memory_order_relaxed);
  }

  /**
   * @brief The pixel ratio of the view being presented, or zero when unknown.
   *
   * Pass it to @c ihs::platform_view::ContentSize to get the size a platform
   * view was laid out at from its (scaled) layer.
   */
  [[nodiscard]] double PresentPixelRatio() const {
    return present_pixel_ratio_.load(std::memory_order_relaxed);
  }

 protected:
  /// Enable the motion-to-photon profiler for this backend if IVI_M2P_PROFILE
  /// is set. Called from the DRM/KMS backend constructors.
  void InitMotionToPhoton() {
    m2p_enabled_ = profiling::MotionToPhoton::Enabled();
  }

  profiling::MotionToPhoton m2p_;
  bool m2p_enabled_ = false;

#if BUILD_HUD
  ihs::hud::HudConfig hud_config_{};
  bool hud_config_enable_{false};
#endif

 private:
  // Raster thread writes it before a present and reads it during one; atomic
  // so a stray read from another thread is not a data race.
  std::atomic<double> present_pixel_ratio_{0.0};
};
