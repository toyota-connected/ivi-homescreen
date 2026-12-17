// @copyright Copyright (c) 2022 Woven Alpha, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include "config/common.h"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "configuration/configuration.h"
#include "display/idisplay.h"
#include "display/output.h"
#include "flutter/fml/macros.h"
#include "flutter_desktop_view_controller_state.h"
#include "view/display_metadata.h"
#include "view/output_report.h"
#include "view/platform_view_scene.h"
#if BUILD_ACCESSIBILITY
#include "shell/accessibility/accessibility_tree.h"
#endif
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
#include "wayland/window.h"
#endif

#include <flutter_homescreen.h>
#include <vector>

#ifdef ENABLE_PLUGIN_COMP_SURF
#include "compositor_surface.h"
#endif
#ifdef ENABLE_PLUGIN_COMP_REGION
#include "plugins/comp_region/comp_region.h"
#endif

#if BUILD_COMPOSITOR
#include "view/compositor_surface_interface.h"
#endif

class IDisplay;
// WaylandWindow / Display are forward-declared unconditionally so
// shared_ptr<WaylandWindow> members and the GetWindow() accessor
// compile across all backends. The class definitions are only
// available when a Wayland backend is selected (wayland/window.h
// is conditionally included above); make_shared<WaylandWindow> +
// any method call require the complete type, so those sites are
// guarded with #if BUILD_BACKEND_WAYLAND_EGL || …_VULKAN. The
// non-Wayland binaries hold a default-null shared_ptr; callers
// (engine.cc, mouse_cursor_handler.cc) already null-check.
class Display;
class WaylandWindow;
class Engine;
class Backend;
class PlatformHandler;
class PlatformChannel;
class PlatformViewRegistry;
namespace flutter {
class KeyEventHandler;
}
// m_backend is a polymorphic std::shared_ptr<Backend> (built by
// Backend::Create); concrete backend types are no longer named here.
class Backend;
#ifdef ENABLE_PLUGIN_COMP_SURF
class CompositorSurface;
#endif

class TaskRunner;

class FlutterView {
 public:
  /**
   * @param name  This view's identity, assigned by App and unique among live
   *              views. It names the view's semantics tree and is handed to the
   *              application so its tools can say which view they act on, so
   *              one view is one name everywhere it is addressed from.
   */
  FlutterView(Configuration::Config config,
              size_t index,
              std::string name,
              const std::shared_ptr<IDisplay>& display);

  /// This view's identity; see the constructor.
  [[nodiscard]] const std::string& GetName() const { return m_name; }
  ~FlutterView();

  /**
   * @brief Run Tasks
   * @return void
   * @relation
   * wayland, flutter
   */
  void RunTasks();

  /**
   * @brief Whether this view has work that must be pumped at frame cadence.
   *
   * True when compositor-surface plugins are active (they drive their own
   * rendering via RunTask each tick). Used by App::Loop to decide whether it
   * may block idle or must keep ticking at the refresh rate.
   * @return bool
   * @relation
   * flutter
   */
  [[nodiscard]] bool NeedsPeriodicPump() const;

  /**
   * @brief Initialize
   * @return void
   * @relation
   * wayland, flutter
   */
  /// Bring the engine up. Returns false when the view cannot run -- its backend
  /// failed to initialize, or the engine refused to start.
  ///
  /// A failure here used to exit the process. With several views in one process
  /// that is the wrong call: one bundle naming a connector that is not plugged
  /// in would take the cluster down with it. The caller decides, because only
  /// it knows whether anything else is already running.
  [[nodiscard]] bool Initialize();

  /**
   * @brief Get the WaylandWindow associated with this view.
   * @return The shared_ptr; default-constructed null on the DRM and
   *         software backends (no Wayland surface). Callers must
   *         null-check before dereferencing.
   */
  std::shared_ptr<WaylandWindow> GetWindow() { return m_wayland_window; }

  /**
   * @brief Get Backend
   * @return Backend*
   * @retval Backend pointer
   * @relation
   * wayland, flutter
   */
  [[nodiscard]] Backend* GetBackend() const { return m_backend.get(); }

  // Re-send FlutterEngineDisplay metadata (extent, refresh rate, effective
  // pixel ratio) to a running engine. Called by WaylandWindow::ApplyScale when
  // the surface scale changes, and by App when an output transition moves a
  // view or gives it an output back (#760); safe no-op before the engine runs.
  // The output this view is on was reconfigured: let the backend re-resolve
  // its mode. True when it adopted a change, so the caller knows whether
  // re-reporting display metadata says anything new (#765). False while an
  // extent change waits to be adopted: the extent-adopted handler re-sends the
  // metadata with the window metrics it goes with.
  // Non-const: with [view] reference_dpi it re-resolves the pixel ratio.
  [[nodiscard]] bool OnOutputReconfigured();

  // An output this view's engine drives as an additional view (a second
  // [[view.output]]) appeared or was reconfigured: let the backend re-pick its
  // mode and, when it moved, re-send that view's window metrics (#856). A no-op
  // for any other output. @p device is the card the output is on, empty for
  // the view's own.
  void OnAdditionalOutputChanged(std::string_view output_name,
                                 std::string_view device = {});

  // The part of the above for an output that went away: present it again if
  // it is connected and can be set up. False when it was not away, or cannot
  // be yet.
  bool BringBackAdditionalOutput(std::string_view output_name,
                                 std::string_view device);

  // That output's connector went away (#1009): the backend stops presenting
  // to it, and its [[view.output]] on_disconnect decides the view's fate --
  // suspend keeps it in the engine, teardown removes it until the connector
  // is back. A no-op for any other output.
  void OnAdditionalOutputRemoved(std::string_view output_name,
                                 std::string_view device = {});

  // Wayland: match [[view.output]] entries 2..N against the live wl_outputs
  // again after one came, went or changed. An entry whose output appeared
  // gets its window and view; one whose output went (or that now matches a
  // different one) loses them, and moves when it matches elsewhere (#963).
  // Must not run inside Wayland dispatch: making a window waits for its
  // configure. A no-op elsewhere.
  void SyncAddedViews();

  void UpdateDisplayMetadata() const;

  /**
   * @brief Get an index of flutter views
   * @return uint64_t
   * @retval index
   * @relation
   * internal
   */
  [[nodiscard]] uint64_t GetIndex() const { return m_index; }

  /**
   * @brief The output this view is presenting on, by name.
   *
   * What the view is actually on, which is not always what its config asked
   * for -- a backend falls back to its own pick when no [view.output]
   * constraint resolves. A hotplug listener re-resolves the constraint and
   * compares it with this to decide whether anything has to move.
   *
   * @return the output name in the form OutputInfo::name carries (e.g.
   *         "DSI-1"); nullopt when neither the backend nor the view can name
   *         one -- the software backend, or a Wayland output whose first
   *         wl_output.done has not landed.
   * @relation
   * internal
   */
  [[nodiscard]] std::optional<std::string> BoundOutput() const;

  /**
   * @brief As BoundOutput(), with the output's handle where the view knows it.
   *
   * A Wayland output's name can be empty, so App compares outputs by this.
   * The DRM backends report a connector name only (handle 0).
   */
  [[nodiscard]] std::optional<homescreen::OutputRef> BoundOutputRef() const;

  /**
   * @brief The engine's platform view registry, or nullptr before Initialize().
   *
   * The registry hangs off the engine state, which the view can reach and an
   * outside caller cannot (m_flutter_engine is private). App needs it to
   * dispatch per-view plugin callbacks such as renegotiate.
   *
   * Platform thread only, as PlatformViewRegistry requires.
   *
   * @relation
   * internal
   */
  [[nodiscard]] PlatformViewRegistry* GetPlatformViewRegistry() const;

  /**
   * @brief Tell this view's engine the system is low on memory (#992).
   * @return false before Initialize() or once the engine is gone
   */
  bool NotifyLowMemory() const;

  /**
   * @brief Which platform views each presented frame composites; the engine
   * feeds it every frame, and it suspends the views that leave the scene.
   * @relation
   * internal
   */
  [[nodiscard]] PlatformViewScene& GetPlatformViewScene() {
    return m_platform_view_scene;
  }

  /**
   * @brief Whether platform view @p id is suspended for having left the
   * scene.
   * @relation
   * internal
   */
  [[nodiscard]] bool PlatformViewSceneSuspended(const int64_t id) const {
    return m_platform_view_scene.Suspended(id);
  }

  /**
   * @brief The config this view was built from.
   *
   * The [view.output] constraint lives here, and re-resolving it is how a
   * hotplug listener decides whether the view still belongs where it is.
   *
   * @relation
   * internal
   */
  [[nodiscard]] const Configuration::Config& GetConfig() const {
    return m_config;
  }

  /**
   * @brief Run @p fn on the Flutter platform thread.
   *
   * Output events reach App on its own reactor thread -- the one reading the
   * Wayland fd -- and PlatformViewRegistry may only be touched on the platform
   * thread, which TaskRunner owns separately. This is the hop between them.
   *
   * @return false if the engine is not running, in which case @p fn is not
   *         called and never will be.
   * @relation
   * internal
   */
  bool PostToPlatformThread(std::function<void()> fn) const;

  /**
   * @brief Forget the output this view was placed on, because it is gone.
   *
   * Until NoteOutputReturned(), BoundOutputRef() reports none, whatever the
   * backend says: a DRM backend goes on naming the connector it drives while
   * that is unplugged. Without this a replug of the same name looks like
   * "already there", and the view is never resumed.
   *
   * @relation
   * internal
   */
  void NoteOutputLost() {
    m_wayland_bound_output.reset();
    m_output_lost = true;
  }
  /// The view has an output again; BoundOutputRef() says which.
  void NoteOutputReturned() { m_output_lost = false; }

  /**
   * @brief Park the view: tell its platform views to stop producing.
   *
   * For a view whose output went away. The engine keeps running and the
   * surface is kept, so returning is immediate -- what stops is the plugin
   * side, which is where the cost of an unseen view actually is: a camera or
   * video plugin holding a decoder busy for a display nobody can look at.
   *
   * Frame production stops too, by withholding the vsync baton rather than by
   * tearing the source down: Flutter asked for a frame and gets no answer, so
   * the UI thread, rasterizer, GPU and scanout all go quiet, and unparking
   * hands back the baton it was holding. That is reversible, which
   * StopVsyncMonitor is not.
   *
   * Idempotent: suspending a suspended view does nothing, so repeated output
   * events do not re-notify plugins.
   *
   * @relation
   * internal
   */
  void Suspend();

  /**
   * @brief Unpark the view; the inverse of Suspend().
   * @relation
   * internal
   */
  void Resume();

 private:
  // The one place the parked state changes: parks/unparks frame production and
  // then tells the plugins. Public entry points are Suspend()/Resume().
  void SetSuspended(bool suspended);

  // The extent and surface scale this view reports right now, from whichever
  // backend is active at RUNTIME -- DRM and software adopt the panel's mode,
  // Wayland the window -- falling back to the configured dimensions when no
  // backend answers. Shared by the start-up notify and every re-notify after
  // it, so an output change cannot report a differently shaped display than
  // start-up did (#760).
  [[nodiscard]] homescreen::ViewExtent ResolveViewExtent() const;

  // View 0's pixel ratio: one the app set (SetAppPixelRatio), else
  // ConfiguredPixelRatio().
  [[nodiscard]] double PixelRatio() const;

  // [view] pixel_ratio when set, else the ratio ResolveAutoPixelRatio derived
  // from reference_dpi, else 1.0.
  [[nodiscard]] double ConfiguredPixelRatio() const;

  // The ratio the app set for @p view_id, if it set one.
  [[nodiscard]] std::optional<double> AppPixelRatio(int64_t view_id) const;

  // An additional output's pixel ratio: one the app set for @p view_id, else
  // ConfiguredPixelRatio()'s rules applied to that output's own density
  // (OutputDensityDpi).
  [[nodiscard]] double OutputPixelRatio(
      int64_t view_id,
      std::optional<double> density_dpi) const;

  // Tells the engine about every display it draws to: @p primary, view 0's,
  // then one per additional output, each under DisplayIdForView. Records the
  // same as OutputReports, and sends ihs/platform outputChanged when they
  // moved.
  void NotifyDisplays(FlutterEngineDisplay primary) const;

  // Where a view's pixel ratio comes from, for getOutput: "pixel_ratio",
  // "reference_dpi" or "default". @p density_dpi is the view's output's.
  [[nodiscard]] std::string PixelRatioSource(
      int64_t view_id,
      std::optional<double> density_dpi) const;

#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  // [[view.output]] entry 2..N: view 1..N of this engine, with a window of
  // its own while its output is there (#963).
  struct AddedView {
    int64_t view_id = 0;
    uint32_t surface_id = 0;  // ivi surface id; 0 without one
    bool usable = true;       // false: its surface id collides
    uint64_t output = 0;      // OutputInfo::handle its window is on
    std::shared_ptr<WaylandWindow> window;
  };
  void InitAddedViews();
  bool CreateAddedWindow(Display& wl, AddedView& view, uint64_t output);
  void JoinAddedView(Display& wl, const AddedView& view) const;
  static void DropAddedView(AddedView& view);
#endif
  // With [view] reference_dpi and no pixel_ratio: the output's pixel density
  // over reference_dpi, from the physical size the backend reports.
  void ResolveAutoPixelRatio();
  // ResolveAutoPixelRatio again, after the output changed: the new ratio when
  // it moved, nullopt when it did not or does not depend on the panel.
  [[nodiscard]] std::optional<double> ReResolvePixelRatio();
  // The first output has another extent: lay the view out at it, with the
  // ratio that goes with the output now there, and tell the pointer input.
  void ResizeToOutput();

 public:
  [[nodiscard]] bool IsSuspended() const { return m_suspended; }

  /// Each view's output as last reported to the engine, view 0 first, for
  /// ihs/platform getOutput (#953). Empty before the engine runs. Any thread.
  [[nodiscard]] std::vector<OutputReport> OutputReports() const;

  /// What ihs/platform setPixelRatio and resetPixelRatio did (#953).
  enum class SetRatioResult { kDone, kUnknownView, kNotSupported, kNotRunning };

  /// Set the pixel ratio of one of this engine's views, or with nullopt hand
  /// it back to the config. An app's ratio wins over [view] pixel_ratio and
  /// reference_dpi, and survives a reconfigure, until reset. Sent to the
  /// engine at once. Platform thread.
  SetRatioResult SetAppPixelRatio(int64_t view_id, std::optional<double> ratio);

  /// What ihs/platform resize and resetSize did (#953).
  enum class ResizeResult {
    kRequested,     // under way; outputChanged reports the new size
    kUnknownView,   // no such view on this engine
    kNotSupported,  // this backend, or this window, cannot be resized
    kNotRunning,
  };

  /// Size view @p view_id to @p width x @p height physical px, or with
  /// nullopt back to the size it had before. drm-kms-egl frames view 0 at that
  /// size on its mode, clamped to it; a Wayland window that is not
  /// fullscreen or maximized resizes itself, at the output's scale. Neither
  /// is done by the time this returns. Platform thread.
  ResizeResult ResizeView(int64_t view_id,
                          std::optional<uint32_t> width,
                          std::optional<uint32_t> height);

  /// This view's platform task runner, or nullptr before Initialize(). Exposed
  /// for the OSGi host, which pins a critical bundle's engine thread to the
  /// core its manifest names -- the thread belongs to the runner, and nothing
  /// else outside the view can reach it.
  [[nodiscard]] TaskRunner* GetPlatformTaskRunner() const;

  /**
   * @brief Get pointer to Display object
   * @return Display*
   * @relation
   * internal
   */
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  [[nodiscard]] Display* GetDisplay() const;
#endif

  /**
   * @brief Get the view's display as the backend-agnostic IDisplay.
   * @return IDisplay* — set at construction (never null); valid on every
   *         backend (Wayland Display, DrmDisplay, SoftwareDisplay). Use this
   *         for backend-neutral display calls (e.g. ActivateSystemCursor)
   *         instead of reaching through a concrete window type.
   * @relation
   * internal
   */
  [[nodiscard]] IDisplay* GetIDisplay() const { return m_display.get(); }

#ifdef ENABLE_PLUGIN_COMP_SURF
  /**
   * @brief Create a surface ofr a compositor surface plugin
   * @param[in] h_module Handle of a module
   * @param[in] assets_path Path of assets
   * @param[in] cache_path Path of cache
   * @param[in] misc_path Path of misc
   * @param[in] type Type of a surface
   * @param[in] z_order Z order of a surface
   * @param[in] sync Sync of a surface
   * @param[in] width Width of a surface
   * @param[in] height Height of a surface
   * @param[in] x X of a surface
   * @param[in] y Y of a surface
   * @return size_t
   * @retval a memory size of a surface
   * @relation
   * plugin, wayland
   */
  size_t CreateSurface(void* h_module,
                       const std::string& assets_path,
                       const std::string& cache_path,
                       const std::string& misc_path,
                       CompositorSurface::PARAM_SURFACE_T type,
                       CompositorSurface::PARAM_Z_ORDER_T z_order,
                       CompositorSurface::PARAM_SYNC_T sync,
                       int width,
                       int height,
                       int32_t x,
                       int32_t y);

  /**
   * @brief Dispose a surface of a compositor surface plugin
   * @param[in] index Index of a surface
   * @return void
   * @relation
   * plugin, wayland
   */
  void DisposeSurface(int64_t index);

  typedef std::map<int64_t, std::unique_ptr<CompositorSurface>> surface_array_t;
  surface_array_t m_comp_surf;

  /**
   * @brief Get a surface context of a compositor surface plugin
   * @param[in] index Index of a surface
   * @return void*
   * @retval a surface context
   * @relation
   * plugin, wayland
   */
  void* GetSurfaceContext(int64_t index);
#endif

#ifdef ENABLE_PLUGIN_COMP_REGION
  /**
   * @brief Clear a region of a subsurface
   * @param[in] type Type of a region
   * @return void
   * @relation
   * wayland
   */
  void ClearRegion(const std::string& type) const;

  /**
   * @brief Set a region of a subsurface
   * @param[in] type Type of a region
   * @param[in] regions Regions of subsurfaces
   * @return void
   * @relation
   * wayland
   */
  void SetRegion(
      const std::string& type,
      const std::vector<CompositorRegionPlugin::REGION_T>& regions) const;
#endif

#if BUILD_COMPOSITOR
  /**
   * @brief Register a plugin-provided @c ICompositorSurface for a
   * platform-view identifier. Forwards to the active backend's compositor.
   *
   * Called by plugins that implement a platform view and want to render
   * into a backing store under the compositor API. Must be paired with
   * @c UnregisterCompositorSurface. Passing a null @p surface unregisters.
   */
  void RegisterCompositorSurface(FlutterPlatformViewIdentifier id,
                                 std::shared_ptr<ICompositorSurface> surface);

  void UnregisterCompositorSurface(FlutterPlatformViewIdentifier id);

  /**
   * @brief Notify a registered surface of a size change.
   *
   * Invoked by @c PlatformViewsHandler when the Dart widget resizes.
   * No-op when @p id is not registered.
   */
  void ResizeCompositorSurface(FlutterPlatformViewIdentifier id,
                               int32_t width,
                               int32_t height);
#endif

#if BUILD_WATCHDOG
  void PetWatchdogViaCallback();
#endif

  FML_DISALLOW_COPY_AND_ASSIGN(FlutterView);

 private:
  // One polymorphic Backend, built by Backend::Create(). Backend-specific
  // operations are reached via dynamic_cast where still needed.
  std::shared_ptr<Backend> m_backend;
  std::shared_ptr<IDisplay> m_display;
  // Default-null on non-Wayland backends (only assigned under the
  // BUILD_BACKEND_WAYLAND_* gate in flutter_view.cc::Initialize).
  std::shared_ptr<WaylandWindow> m_wayland_window;
  // [[view.output]] entries 2..N, views 1..N (#963). After m_wayland_window,
  // so their windows go first.
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  std::vector<AddedView> m_added_views;
#endif
  // DRM additional views taken out of the engine while their connector is
  // gone (on_disconnect = teardown), to add back on its return (#1009).
  // Platform thread.
  std::vector<int64_t> m_unplugged_views;
  std::shared_ptr<Engine> m_flutter_engine;
#if BUILD_ACCESSIBILITY
  std::shared_ptr<AccessibilityTree> m_accessibility_tree;
#endif
  const Configuration::Config m_config;
  // Set by ResolveAutoPixelRatio (reference_dpi); see PixelRatio().
  std::optional<double> m_auto_pixel_ratio;

  // What NotifyDisplays last told the engine, per view. NotifyDisplays runs on
  // the app thread and the platform strand; getOutput reads it on the platform
  // thread.
  mutable std::mutex m_output_reports_mu;
  mutable std::vector<OutputReport> m_output_reports;

  // Ratios the app set per view (SetAppPixelRatio). Written on the platform
  // thread, read wherever a ratio is resolved.
  mutable std::mutex m_app_pixel_ratio_mu;
  std::map<int64_t, double> m_app_pixel_ratio;
  std::shared_ptr<PlatformChannel> m_platform_channel;
  size_t m_index;
  // Assigned by App; see the constructor.
  std::string m_name;

  std::unique_ptr<FlutterDesktopViewControllerState> m_state;

  // Non-owning pointer to the KeyEventHandler in
  // m_state->keyboard_hook_handlers[0].
  // Stored at construction so that Initialize() can call
  // SetEngine/SetTextInputPlugin without a dynamic_cast + assert
  // (important for release builds)
  flutter::KeyEventHandler* m_key_event_handler{};

  uint64_t m_pointer_events{};

  // The Wayland output this view was placed on, by name and handle -- from the
  // index actually used, so it is set whether the placement came from
  // [view.output], from wl_output_index, or from the default. The DRM side is
  // not mirrored here: DrmBackend knows which connector it programmed, so
  // BoundOutput() asks it rather than keeping a second copy that could
  // disagree.
  std::optional<homescreen::OutputRef> m_wayland_bound_output;
  // Between NoteOutputLost() and NoteOutputReturned(). Platform thread.
  bool m_output_lost{false};

  // Parked: the view's output went away and its platform views were told to
  // stop producing. Not a teardown -- the engine and surface are untouched.
  bool m_suspended = false;

  // Platform views in and out of the scene, frame by frame; a view that
  // leaves it is suspended on its own, parked view or not.
  PlatformViewScene m_platform_view_scene;

  // What each platform view was last told, suspended or not. Platform thread.
  // A scene change is delivered as the state current when its task runs, and
  // not at all when that is what the plugin has: a platform view moving from
  // view 0 to view 1 leaves view 0's frame before it enters view 1's, in one
  // raster turn, and should not be paused for it (#965).
  std::unordered_map<int32_t, bool> m_pv_told_suspended;

 public:
  // Tell platform view @p id it is suspended or not, and remember it; with
  // @p if_changed, only when that is news. Platform thread.
  void TellPlatformViewSuspended(int32_t id, bool suspended, bool if_changed);

 private:
  // Temporary owner of FlutterDesktopEngineState between FlutterView
  // construction (where engine_state is allocated and populated) and
  // Initialize() (where it's moved into m_flutter_engine via
  // Engine::TakeEngineState). After the move this is null; lifetime
  // belongs to m_flutter_engine so engine_state outlives
  // FlutterEngineDeinitialize. m_state->engine_state is a non-owning
  // raw pointer to the same target throughout.
  std::unique_ptr<FlutterDesktopEngineState> m_pending_engine_state;

  static void RegisterPlugins(FlutterDesktopEngineRef engine);
};
