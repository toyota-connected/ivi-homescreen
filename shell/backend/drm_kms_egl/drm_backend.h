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

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "asio/posix/stream_descriptor.hpp"
#include "asio/steady_timer.hpp"
#include "backend/common/damage_since.h"
#include "backend/common/stall_detector.h"

#include <drm-cxx/core/device.hpp>

#include <shell/platform/embedder/embedder.h>

#include "backend/backend.h"
#include "backend/drm_kms_egl/drm_output_context.h"
#include "backend/drm_kms_egl/flip_sink.h"
#include "input/view_input.h"
#include "view/display_rotation.h"
#include "view/presentation.h"
#include "vsync/ivsync_provider.h"

class DrmCompositor;
class DrmDisplay;
class DrmOtherCard;
class TaskRunner;
namespace ihs::hud {
class GlHud;
}  // namespace ihs::hud

#if HAVE_DRM_CAPTURE
#include "drm_capture.h"
#endif

namespace homescreen {
class DrmCapture;
class DrmCursor;
class GlCursor;
class GlTurn;
class ICursorPositionSink;
class DrmSession;
}  // namespace homescreen

// Defined in driver_probe.h — forward-declared here so DrmBackend can hold
// a std::unique_ptr<Resolved> without pulling that header into every TU.
namespace homescreen::driver_probe {
struct Resolved;
}

namespace drm_config {

// Each user-facing knob is tristate: kAuto lets DriverProbe resolve it
// based on cap queries + driver name. Explicit values override the probe.
// kRoot: as kAuto, but Flutter draws one picture and no platform views, and
// only what changed of it. The Vulkan backend's kGl is that already.
enum class Compositor : uint8_t { kAuto, kPlanes, kGl, kRoot };
enum class Modeset : uint8_t { kAuto, kLegacy, kAtomic };
enum class TriState : uint8_t { kAuto, kYes, kNo };
// 32-bit formats + RGB565. Byte order matters for scanout: XRGB vs. XBGR
// differ only in R/B lane ordering, and drivers often advertise just one.
// RGB565 is the fallback for low-end fb drivers (tilcdc, panel-mipi-dbi,
// etc.) whose primary plane doesn't advertise any 32-bit format.
enum class PrimaryFormat : uint8_t {
  kAuto,
  kXrgb8888,
  kXbgr8888,
  kArgb8888,
  kAbgr8888,
  kRgb565,
};

}  // namespace drm_config

struct DrmConfig {
  std::string drm_device;
  // Unset = use the connector's preferred mode as-is (engine + FB at mode
  // size, no framing). Set = use preferred mode for CRTC but size the FB
  // at (width, height) and center it on screen with black borders.
  std::optional<uint32_t> width;
  std::optional<uint32_t> height;
  bool debug_backend{false};

  // Frames the present path allows in flight (--drm-pipeline-depth).
  //
  // 1 (default) is the historical behavior: Present() waits out the pending
  // page flip before it swaps, so the raster thread is idle for whatever is
  // left of the current scanout. Measured on a 1280x720@60 panel, that wait
  // is ~93% of Present -- wait_flip ~13ms against a ~0.9ms swap -- which
  // leaves the frame no headroom: work that runs a millisecond long misses
  // the vsync and repeats a frame. 7.3% of frame intervals came back at two
  // periods.
  //
  // 2 queues the finished frame instead of blocking on the flip, and the
  // flip-complete handler commits it. The engine already hands us frame N+1
  // while flip N is in flight (the vulkan backend's ring relies on the same
  // thing), so this is the EGL path catching up to it. KMS still takes one
  // flip per CRTC at a time; what changes is that the raster thread stops
  // waiting for it. Costs up to one frame of latency and needs a third gbm
  // buffer -- with only two, eglSwapBuffers blocks for a free one and the
  // behavior degrades to depth 1 rather than breaking.
  uint32_t pipeline_depth{1};

  // Skip HW cursor creation entirely (the global --disable-cursor /
  // disable_cursor config). Pointer events still reach Flutter; there is
  // just no DRM cursor sprite. Equivalent to the IVI_DRM_CURSOR=0 env.
  bool disable_cursor{false};

  // XCursor theme name for the HW cursor sprite (global.cursor_theme). Empty =
  // drm-cxx Theme::discover()'s default ($XCURSOR_THEME, then "default"). The
  // Wayland backend already consumes cursor_theme; this carries it to the DRM
  // hardware cursor so the DRM path honors the same config instead of
  // auto-discovering whatever theme happens to be first on the search path.
  std::string cursor_theme{};

  // Stage the HW cursor into the compositor's atomic commit instead of
  // letting it self-commit (DrmCursor staged mode). kAuto (the default)
  // resolves per driver in DrmBackend::Create: enabled only on nvidia-drm,
  // where a separate cursor commit on the CRTC starves the compositor's
  // PAGE_FLIP_EVENT (content freezes on pointer motion). Everywhere else the
  // self-committing cursor is used — staging it instead couples cursor motion
  // to Flutter frame production, so the cursor stalls whenever the UI is idle.
  // kYes forces staging, kNo forces self-commit. No effect without a
  // compositor.
  drm_config::TriState stage_cursor{drm_config::TriState::kAuto};

  // Unset = pick the highest-ranking connected connector (internal panels
  // preferred, then cable-out). Set = pick the connector whose name
  // (e.g. "eDP-1", "HDMI-A-1") matches; init fails if no such connector
  // is connected. Name format matches --drm-list-modes output.
  std::optional<std::string> connector_name{};

  // wayland-leased-drm: the leased connector's DRM object id. Takes precedence
  // over connector_name and the rank heuristic -- on a lease the compositor
  // decides which connector we get, so neither an operator's name pin nor a
  // "prefer internal panels" ranking has standing. A lease may contain more
  // than one connector (the requested set is only a suggestion), so without
  // this the rank heuristic can drive the wrong panel and leave the requested
  // one dark. 0 = not leased; use the rules above.
  uint32_t lease_connector_id{0};

  // wayland-leased-drm: polled before each commit. A revoked lease's KMS
  // objects are gone from the fd's view, so every commit naming them fails and
  // produces no PAGE_FLIP_EVENT. Empty = never gated (the path-opened tiers,
  // which have no lease to lose).
  std::function<bool()> lease_revoked{};

  // Unset = pick the connector's preferred mode (DRM_MODE_TYPE_PREFERRED).
  // Set = pick the first mode matching the spec "<W>x<H>@<R>" (e.g.
  // "1920x1080@120"). Refresh is matched against drmModeModeInfo::vrefresh
  // (integer Hz). Init fails if no matching mode is found.
  std::optional<std::string> mode_spec{};

  // User-facing knobs. All default to kAuto; DriverProbe resolves them
  // into the concrete values stored on DrmBackend::resolved_. See
  // driver_probe.h for the resolution rules.
  drm_config::Compositor compositor{drm_config::Compositor::kAuto};
  drm_config::Modeset modeset{drm_config::Modeset::kAuto};
  drm_config::TriState allow_nonblock_modeset{drm_config::TriState::kAuto};
  drm_config::PrimaryFormat primary_format{drm_config::PrimaryFormat::kAuto};
  drm_config::TriState overlay_planes{drm_config::TriState::kAuto};
  drm_config::TriState explicit_sync{drm_config::TriState::kAuto};
  drm_config::TriState async_flip{drm_config::TriState::kAuto};

  // --drm-no-seat: the session is forced null (see DrmDisplay) so InitDrm
  // takes the direct-open path. This additionally suppresses the
  // foreground-VT guard there, since the operator has explicitly opted into
  // driving the device with no seat/VT arbitration (headless/SSH/kiosk).
  // drmSetMaster is still required and still enforced.
  bool no_seat{false};

  // --drm-rotation: 0, 90, 180 or 270, counter-clockwise as DRM_MODE_ROTATE_*
  // reads. Turned on the GPU (#848), not by a plane, so it works on a display
  // whose planes cannot rotate. Flutter renders at the turned extent; the
  // scanout stays the full mode. Needs BUILD_COMPOSITOR.
  int rotation{0};

  // [global] msaa_samples / --msaa-samples: samples per pixel in the backing
  // stores Flutter renders into, under Impeller only (DrmCompositor). Unset,
  // 0 or 1 renders single-sample. Off unless set: every backing store pays
  // for its own samples and resolve, and each overlay above a platform view
  // is a store of its own. Unset is told apart from 0 so the startup log can
  // say that Impeller is drawing without anti-aliasing.
  std::optional<uint32_t> msaa_samples{};
};

// PrintDrmModes / ConnectorTypeName moved to display/drm_mode_list.h so the
// --drm-list-modes path is shared verbatim with the drm_kms_vulkan backend.

class DrmBackend : public Backend, public IFlipSink {
  friend class DrmCompositor;

 public:
  // `session` may be null — when libseat isn't available we fall back to
  // opening the DRM device directly and keeping the legacy foreground-VT
  // check and drmSetMaster call. When non-null, the seat provider owns
  // master handoff on VT switch so both are skipped. The caller retains
  // ownership of the session; it must
  // outlive the backend.
  // @p shared_device is the card opened + held at master by the device-context
  // (DrmDisplay::SharedDevice); the backend scans out through it without taking
  // master itself. It is non-owning and must outlive the backend.
  // @p display is the device-context; the compositor uses it to reserve/exclude
  // planes so co-tenant views on the same card don't collide on a shared
  // overlay. Non-owning; outlives the backend.
  static std::unique_ptr<DrmBackend> Create(const DrmConfig& cfg,
                                            homescreen::DrmSession* session,
                                            drm::Device* shared_device,
                                            DrmDisplay* display);

  // The device-context this backend scans out through (plane reservation).
  [[nodiscard]] DrmDisplay* display() const { return drm_display_; }

#if BUILD_COMPOSITOR
  // The compositor driving this backend's own CRTC (the implicit view, id 0).
  // Null before Create finishes. Exposed for tests that drive the compositor
  // directly; the shell reaches it through the view_id map instead.
  [[nodiscard]] DrmCompositor* compositor() const { return compositor_.get(); }

  // What the last Present() did with the frame it was given: the serial it
  // was committed under, which the flip that shows it reports back to the
  // compositor (DrmCompositor::OnLegacyFlipPresented), or 0 when it never
  // reached the display. @p immediate is set for a frame that was shown with
  // no flip event to follow -- the initial modeset. Raster thread.
  [[nodiscard]] uint64_t last_present_serial(bool* immediate) const {
    if (immediate != nullptr) {
      *immediate = last_present_immediate_;
    }
    return last_present_serial_;
  }
#endif

  // This backend has planes, so it has an opinion: delegate to the compositor
  // that owns the plane table. See Backend::ReconcileScanoutModifier.
  [[nodiscard]] bool ReconcileScanoutModifier(
      uint32_t fourcc,
      uint64_t* modifier) const override;

  ~DrmBackend() override;

  DrmBackend(const DrmBackend&) = delete;
  DrmBackend& operator=(const DrmBackend&) = delete;

  void Resize(size_t index, Engine* engine, int32_t w, int32_t h) override;
  void CreateSurface(size_t, struct wl_surface*, int32_t, int32_t) override {}
  bool TextureMakeCurrent() override;
  bool TextureClearCurrent() override;
  FlutterRendererConfig GetRenderConfig() override;
  FlutterCompositor GetCompositorConfig() override;
#if BUILD_COMPOSITOR
  // Whether the engine gets a root surface (--drm-compositor=root) in place of
  // a FlutterCompositor. Settled once the engine's switches are.
  [[nodiscard]] bool UsesRootSurface() const;
  // The root surface's callbacks, in the order the engine makes them for a
  // frame. Raster thread, with the engine's context current.
  uint32_t BeginRootFrame(const FlutterSize& size);
  // What the frame begun must draw over, besides what it changes. Valid until
  // the next call.
  const FlutterRect& RootFrameDamage();
  bool PresentRootFrame(const FlutterPresentInfo& info);
#endif
  bool GetEglContext(BackendEglContext* out) const override;
  [[nodiscard]] uint64_t GetKmsDevice() const override;
  [[nodiscard]] uint32_t PlatformViewLatchLeadNs() const override;

  // bind a view id to the compositor that scans it out to its output
  // (a sibling backend's CRTC on the same card). Called by App when it attaches
  // additional views to the one engine whose compositor callbacks live on this
  // (primary) backend. No-op when BUILD_COMPOSITOR is off.
  void RegisterViewOutput(int64_t view_id, DrmCompositor* compositor);

  // resolve a named connector to a distinct (unused) CRTC on this card,
  // build a compositor for it that shares this backend's EGL/GBM, and bind it
  // to view_id (which becomes an added Flutter view). Returns false if the
  // connector isn't connected or no free CRTC remains. No-op / false when
  // BUILD_COMPOSITOR is off.
  //
  // @p rotation turns this output's picture on the GPU, counter-clockwise in
  // degrees, as --drm-rotation turns the primary's (#848): the view is laid
  // out at the turned extent. Anything but 0/90/180/270 is refused.
  //
  // @p device names the card the connector is on when it is not this one
  // (#1004). That card is opened (through the session when there is one), its
  // outputs commit there, and their buffers are drawn here, LINEAR, and
  // imported. Empty, or this card's path, is this card.
  //
  // @p mode, "<W>x<H>@<R>", drives it at that mode rather than the display's
  // preferred one, also after a replug. One the display does not offer is
  // warned about and the preferred one used.
  bool AddOutput(const std::string& connector_name,
                 int64_t view_id,
                 int rotation = 0,
                 const std::string& device = {},
                 const std::string& mode = {});

  // What the seat needs to route input to the view AddOutput made, its layout
  // and touch device aside. An unknown view has no extent.
  [[nodiscard]] homescreen::ViewInput InputForView(int64_t view_id) const;

  // The other cards AddOutput opened, by path, for the display to watch.
  [[nodiscard]] std::vector<std::string> OtherCards() const;
  // Resumes the outputs on the other card at @p device: the session's
  // resume for that card. No-op for a card no output is on, and when
  // BUILD_COMPOSITOR is off.
  void ResumeOtherCard(std::string_view device);

  [[nodiscard]] std::vector<ViewOutputSpec> AdditionalViews() const override;

  // See Backend. Matches the connector by name on this backend's card.
  std::optional<ViewOutputSpec> OnAdditionalOutputReconfigured(
      std::string_view connector_name,
      std::string_view device) override;
  // See Backend (#1009). Its compositor drops presents while it is gone.
  std::optional<int64_t> OnAdditionalOutputRemoved(
      std::string_view connector_name,
      std::string_view device) override;
  std::optional<ViewOutputSpec> OnAdditionalOutputReturned(
      std::string_view connector_name,
      std::string_view device) override;
  // The same for a mode already in hand (a test, or a runtime mode switch).
  std::optional<ViewOutputSpec> RequestAdditionalOutputMode(
      int64_t view_id,
      const drmModeModeInfo& mode);
  // vblank-locked OnVsync via DRM PAGE_FLIP_EVENT. Returns nullptr (so
  // Flutter falls back to its wall-clock scheduler) when the user opts
  // out via IVI_DRM_VSYNC=0 — useful for diagnosing pacing regressions
  // without rebuilding. The trampoline marshals the baton back into
  // SetVsyncBaton, which posts OnVsync onto the platform task runner
  // (Flutter rejects OnVsync from any other thread with
  // kInternalInconsistency).
  VsyncCallback GetVsyncCallback() const override;

#if BUILD_COMPOSITOR
  void RegisterCompositorSurface(
      FlutterPlatformViewIdentifier id,
      std::shared_ptr<ICompositorSurface> surface) override;
  void UnregisterCompositorSurface(FlutterPlatformViewIdentifier id) override;
  void ResizeCompositorSurface(FlutterPlatformViewIdentifier id,
                               int32_t width,
                               int32_t height) override;
#endif

  // A platform view's GL frees, queued from any thread: they need this
  // backend's context, which only the raster thread holds. Run at the top of
  // the next present, or at teardown.
  void ScheduleDeferredDestroy(std::function<void()> fn) override;
  // Runs what ScheduleDeferredDestroy queued. Raster thread, context current.
  void RunDeferredDestroys();

  // True once the lease this backend runs on is revoked, logged the first
  // time. Every output's compositor checks it before it commits: the leased
  // objects are gone from the fd's view, so no commit naming them succeeds.
  [[nodiscard]] bool LeaseRevoked();

  // Without the window surface until UseWindowSurface() asked for it, where
  // the plane compositor is expected to need none.
  bool MakeCurrent() const;
  // Makes the window surface current before anything draws to framebuffer 0,
  // from then on for good. Raster thread, context current.
  [[nodiscard]] bool UseWindowSurface();
  bool ClearCurrent() const;
  bool MakeResourceCurrent() const;
  bool Present();
#if !BUILD_COMPOSITOR
  // Sets @p gl up to turn --drm-rotation without a compositor: the engine's
  // surface_transformation where the engine honors it, GlTurn otherwise.
  void ConfigureTurn(FlutterOpenGLRendererConfig& gl);
#endif

  // Make the next Present() flip also hand the CRTC back from the plane
  // compositor: @p primary at ROTATE_0 showing the new frame, @p overlays off.
  // A legacy page flip touches neither, so a GL frame after scene commits would
  // scan out through the scene's REFLECT_Y and under its overlays. One shot.
  void ResetPlanesOnNextFlip(uint32_t primary, std::vector<uint32_t> overlays);
  // True once a flip has carried that request: the overlays are off when it
  // lands. False again at the next request, or if the flip failed.
  [[nodiscard]] bool PlanesHandedBack() const { return planes_handed_back_; }

  // Park the engine's vsync baton (from VsyncTrampoline) into the shared
  // provider, which returns it when the next page flip completes or — for an
  // idle pipeline — drains it inline. Also caches the engine handle for the
  // session-resume path below.
  void SetVsyncBaton(FLUTTER_API_SYMBOL(FlutterEngine) engine, intptr_t baton);

  // Set the running engine handle so OnSessionResumed can call
  // FlutterEngineScheduleFrame. Wired by FlutterView after Engine::Run
  // succeeds. Stored atomically because reads happen on the libseat
  // dispatch thread.
  void SetEngineHandle(FLUTTER_API_SYMBOL(FlutterEngine) engine) override {
    engine_handle_.store(engine, std::memory_order_release);
    // Re-pass engine+runner to the provider. If the runner isn't wired yet
    // this stores a null runner; SetPlatformTaskRunner re-pumps SetEngine
    // once it is, and the provider's #210 kick latch drains any parked baton.
    vsync_.SetEngine(engine,
                     platform_task_runner_.load(std::memory_order_acquire));
  }

  // Hand over the platform task runner so PostOnVsync can marshal back
  // to the FlutterEngineRun thread. Wired by FlutterView from the same
  // post-Engine::Run hook that installs the engine handle. Also starts
  // the asio-based flip monitor on the runner's io_context — without
  // that the drm fd is only polled from WaitForPendingFlip on the
  // rasterizer thread, which deadlocks with vsync_callback because the
  // next Present never starts (it's waiting on OnVsync, which is
  // waiting on PAGE_FLIP_EVENT to be drained).
  void SetPlatformTaskRunner(TaskRunner* runner) override;

  // Called on the platform strand after an extent change has been applied, so
  // the view can re-send the window metrics (the engine's viewport is sized to
  // the old extent) and the display metadata. Wired by FlutterView from the
  // same post-Engine::Run hook that installs the engine handle; the raster
  // thread reads it under pending_extent_mu_ because that hook races the first
  // present.
  void SetExtentAdoptedHandler(std::function<void()> handler);

  // Cancel the pending async_wait on flip_descriptor_ and detach the fd.
  // MUST be called from FlutterView::~FlutterView before m_flutter_engine
  // destructs — otherwise TaskRunner::~TaskRunner blocks forever joining
  // its io_context worker thread (the async_wait counts as outstanding
  // asio work, so run_one() never returns even after work_.reset()).
  void SetVsyncParked(const bool parked) override { vsync_.SetParked(parked); }

  void StopVsyncMonitor() override;

  // ─── Stall detector ──────────────────────────────────────────────────────
  //
  // A parked vsync baton means Flutter asked for a frame; the baton comes back
  // on the flip event for the commit in flight. If that event never arrives the
  // baton is never returned, no frame is produced, and because no frame is
  // produced Present never runs -- so WaitForPendingFlip's own 100 ms guard
  // never gets a chance to fire either. The display stops until a VT switch.
  // That was #649; its causes are fixed, and this is the net for whatever else
  // loses an event (a driver dropping one, a session paused mid-flip).
  //
  // Runs on the task runner's io_context, which is alive precisely when the
  // present path is not. The policy lives in StallDetector, shared with the
  // DRM-KMS-Vulkan backend; what is ours is the ClearLatch hook, which has to
  // pick between the plane compositor's latch and this one. Built in the
  // constructor, so it is never null and a tick is never a silent no-op.
  void BuildStallDetector();
  std::unique_ptr<StallDetector> stall_;

  // Unified PAGE_FLIP_EVENT dispatcher (drmModeEventContext.page_flip_handler
  // signature). The card's flip-reader thread (owned by DrmDisplay) registers
  // this as the handler; user_data is always a DrmBackend*, so a single reader
  // on the shared fd routes each flip to the backend that committed it. Clears
  // that backend's flip_pending_ and returns its vsync baton (DeliverVsync
  // marshals OnVsync onto the platform runner, so running on the reader thread
  // is safe). Public so DrmDisplay can register it without depending on this
  // (EGL-only) type.
  static void UnifiedPageFlipHandler(int fd,
                                     unsigned int sequence,
                                     unsigned int tv_sec,
                                     unsigned int tv_usec,
                                     void* user_data);

  // Session lifecycle hooks, called from DrmSession's dispatch thread by
  // the libseat trampoline. OnSessionPaused gates the compositor's
  // Present paths and lets the rasterizer drop any flip it had pending;
  // OnSessionResumed clears the pause flag, marks the compositor for a
  // re-modeset on the next commit, and asks the engine to schedule a
  // frame so Flutter actually produces one — without that kick an idle
  // UI never calls Present again and the screen stays blank.
  void OnSessionPaused();
  void OnSessionResumed(int new_fd);

  [[nodiscard]] const drm::Device& device() const { return *drm_dev_; }
  [[nodiscard]] int drm_fd() const { return drm_dev_->fd(); }
  [[nodiscard]] uint32_t connector_id() const { return connector_id_; }
  // The connector this backend modeset, by name. Empty until a connector is
  // picked, which is why it is optional rather than a bare string.
  [[nodiscard]] std::optional<std::string> BoundOutputName() const override {
    return bound_connector_name_;
  }
  // The connector's physical size (EDID, or the panel driver's .size) as the
  // connector reports it -- 0 mm when it has none -- with the mode it goes
  // with: the queued one while an extent change waits for the raster thread.
  // OnOutputReconfigured reads the new panel's millimeters before that change
  // is adopted, and the old mode with them would make a wrong density.
  [[nodiscard]] std::optional<PhysicalOutputSize> PhysicalSize()
      const override {
    drmModeModeInfo mode = mode_;
    if (extent_change_pending_.load(std::memory_order_acquire)) {
      const std::lock_guard<std::mutex> lock(pending_extent_mu_);
      if (pending_extent_mode_.has_value()) {
        mode = *pending_extent_mode_;
      }
    }
    return PhysicalOutputSize{mode.hdisplay, mode.vdisplay, connector_mm_width_,
                              connector_mm_height_};
  }
  // An extent change is queued and not yet adopted: its window metrics are
  // still to come, from the extent-adopted handler.
  [[nodiscard]] bool ExtentChangePending() const {
    return extent_change_pending_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint32_t crtc_id() const { return crtc_id_; }
  [[nodiscard]] uint32_t crtc_index() const { return crtc_index_; }
  // Render size — what the Flutter engine renders at. When the user didn't
  // request a size, this equals the CRTC mode (full-screen). When they did,
  // it's the requested size and the primary plane is centered on the CRTC
  // with black borders. A 90/270 rotation swaps it against the mode: see
  // ExtentsForMode.
  [[nodiscard]] uint32_t width() const { return render_w_; }
  [[nodiscard]] uint32_t height() const { return render_h_; }
  // The configured --drm-rotation, in degrees.
  [[nodiscard]] int rotation() const { return cfg_.rotation; }
  // The configured rotation from the render extent onto the panel (the
  // window surface, at the full mode once rotated).
  [[nodiscard]] DisplayRotation panel_rotation() const {
    return {cfg_.rotation, static_cast<int32_t>(render_w_),
            static_cast<int32_t>(render_h_), static_cast<int32_t>(fb_w_),
            static_cast<int32_t>(fb_h_)};
  }
  // CRTC mode size — what the display is actually driven at.
  [[nodiscard]] uint32_t mode_width() const { return mode_.hdisplay; }
  [[nodiscard]] uint32_t mode_height() const { return mode_.vdisplay; }
  [[nodiscard]] uint32_t vrefresh() const { return mode_.vrefresh; }
  [[nodiscard]] const drmModeModeInfo& mode() const { return mode_; }
  // What a re-resolve should do about a newly reported mode.
  enum class ModeChange {
    kNone,         // same scanout configuration; nothing to do
    kRefreshOnly,  // same extent, different timing: adopt it in place
    kExtent,       // different extent: the scanout ring has to be rebuilt
    // RequestModeChange only: already driving it, and a queued extent change
    // to another mode was dropped. PhysicalSize() moved back with it.
    kExtentCancelled,
  };

  // The FB extent to drive @p mode at: the configured size when one is set,
  // else the mode's own, clamped to the mode either way -- a CRTC_W larger
  // than the mode fails the atomic TEST. Static and taking the request
  // explicitly so bring-up and an extent change share one rule, and so the
  // clamp -- which only a mode smaller than the request makes matter -- is
  // testable without a card.
  [[nodiscard]] static std::pair<uint32_t, uint32_t> FbExtentForMode(
      std::optional<uint32_t> requested_w,
      std::optional<uint32_t> requested_h,
      const drmModeModeInfo& mode);

  // The scanout FB and the extent Flutter renders at, for @p mode. Unrotated
  // they are one and the same, FbExtentForMode's. Rotated, the composite
  // turns the picture onto the panel itself, so the FB is the whole mode and
  // letterboxing is the composite's to do; the render extent is the request
  // clamped to the mode as the turned picture sees it (height first at
  // 90/270).
  struct Extents {
    uint32_t fb_w{0};
    uint32_t fb_h{0};
    uint32_t render_w{0};
    uint32_t render_h{0};
  };
  [[nodiscard]] static Extents ExtentsForMode(
      std::optional<uint32_t> requested_w,
      std::optional<uint32_t> requested_h,
      int rotation,
      const drmModeModeInfo& mode);

  // Compares on timings rather than vrefresh, which is DIV_ROUND_CLOSEST of
  // the real rate and so identical for the 59.94 and 60 Hz variants of a CEA
  // mode (#762) -- the exact case a reconfigure has to notice. Pure, so the
  // three branches are testable without a card.
  [[nodiscard]] static ModeChange ClassifyModeChange(
      const drmModeModeInfo& picked,
      const drmModeModeInfo& current);

  // Ask for @p mode on the next present, classified the same way a connector
  // reconfigure is: a refresh-only change is adopted in place here, an extent
  // change is latched for the raster thread to rebuild the scanout surfaces
  // (ApplyPendingExtentChange), and a mode we are already driving is dropped.
  // Anything but an extent change also drops a queued one, which is for a mode
  // no longer asked for. Returns what it decided. Either adopting branch also
  // kicks a frame, since neither takes effect until a present runs.
  //
  // OnOutputReconfigured is this with the mode re-resolved from the connector
  // first; separate so a caller that already knows the mode -- a test, or a
  // runtime mode switch -- does not have to go through a uevent.
  ModeChange RequestModeChange(const drmModeModeInfo& mode);

  // Render at @p width x @p height from the next present, framed on the
  // current mode as a configured size is; nullopt for either takes the
  // config's again (ihs/platform resize, #953). Clamped to the mode. Adopted
  // like an extent change, so the extent-adopted handler sends the window
  // metrics. False when this build cannot: a turned picture without the
  // compositor, whose engine-side turn was chosen for the startup size.
  bool RequestRenderSize(std::optional<uint32_t> width,
                         std::optional<uint32_t> height);

  // Consume an extent change latched by RequestModeChange: rebuild the scanout
  // surfaces at the new extent, re-arm the modeset, and tell the compositor and
  // the engine. Returns true when one was applied, false when nothing was
  // latched.
  //
  // Raster thread only -- it destroys the surface eglSwapBuffers draws into.
  // Run from both present callbacks rather than from Present(): the
  // renderer's open_gl.present without a compositor, and present_view_callback
  // with one, where the engine calls neither of the others. A rebuild that
  // fails to allocate goes back to the old extent and still tells the view, so
  // the pixel ratio it recorded for the new one is resolved again.
  bool ApplyPendingExtentChange();

  // |Backend| A connector reconfigure: re-run the mode pick and adopt the
  // result. A refresh-only change is adopted here; an extent change is only
  // latched, because reallocating the scanout surfaces belongs to the thread
  // that draws into them (ApplyPendingExtentChange). Returns true when
  // something changed, so the caller knows whether re-reporting display
  // metadata is worth anything.
  bool OnOutputReconfigured() override;

  // |Backend| From the selected mode, not from the vsync provider: the
  // provider's period_ns_ defaults to 60Hz and so cannot say "no mode yet",
  // which is the distinction #732 turns on.
  //
  // From the mode's timings, not its vrefresh: the kernel fills vrefresh with
  // DIV_ROUND_CLOSEST of the real rate, so a 59.94Hz mode reports 60 and the
  // period comes out 16.6us short of a 16.7ms frame (#762). The leading :: is
  // load-bearing -- the member hides the global of the same name.
  // |Backend| The provider whose vblanks ihs_pv_flutter_frame_clock reports.
  // Not with the test accessors below: they are compiled into the unit tests
  // only, and a production shell would have no clock.
  ivi::IVsyncProvider* FrameClockSource() override { return &vsync_; }
  [[nodiscard]] uint32_t RefreshPeriodNs() const override {
    return ModeRefreshPeriodNs(mode_.clock, mode_.htotal, mode_.vtotal);
  }
  [[nodiscard]] EGLDisplay egl_display() const { return egl_display_; }
  [[nodiscard]] gbm_device* gbm() const { return gbm_device_; }

  // Resolved probe output — post-probe, every field is concrete (no kAuto).
  // Forward-declared to avoid a dependency cycle with driver_probe.h;
  // callers that need to read fields include driver_probe.h themselves.
  [[nodiscard]] const homescreen::driver_probe::Resolved& resolved() const {
    return *resolved_;
  }

 private:
  DrmBackend(DrmConfig cfg, homescreen::DrmSession* session);
  // The mode to drive @p connector with -- the --drm-mode spec, else the
  // preferred mode, else the first. nullopt when a spec was given and nothing
  // matches. @p label names the connector in the error messages. Const and
  // side-effect free so a reconfigure can ask without committing (#765).
  [[nodiscard]] std::optional<drmModeModeInfo> SelectMode(
      const drmModeConnector* connector,
      std::string_view label) const;

  bool InitDrm();
  bool InitGbm();
  bool InitEgl();

  // The two scanout surfaces, split out of InitGbm/InitEgl so an extent
  // change re-runs exactly what bring-up ran. Both read fb_w_/fb_h_, so a
  // caller sets those first. Raster thread only once presents are running:
  // the EGL window surface is the one eglSwapBuffers draws into.
  bool CreateGbmSurface();
  bool CreateEglWindowSurface();
  void DestroyScanoutSurfaces();
  // Gives the locked buffers back to the GBM surface. Before the EGL surface
  // goes: a driver keeps the state this touches in it, and frees it with it.
  void ReturnScanoutBuffers();

  // The shared tail of a scanout rebuild: bind the new surfaces, re-arm the
  // modeset, and tell the compositor what it is now committing. Run for both
  // outcomes of an extent change, the new extent and a revert to the old.
  void FinishScanoutRebuild();

  // Post extent_adopted_ onto the platform strand. The raster thread owns the
  // reallocation; only the view knows the engine to re-measure.
  void NotifyExtentAdopted();

  // Make sure a present runs, so a mode change that only takes effect in one
  // reaches the panel on an idle UI.
  void KickFrameForModeChange();
  // Asks for a frame on the platform thread (#959); kSuccess once posted.
  FlutterEngineResult ScheduleFrameOnPlatform(FLUTTER_API_SYMBOL(FlutterEngine)
                                                  engine) const;

  bool SetInitialMode();
  uint32_t AddFb(gbm_bo* bo) const;
  // The framebuffer for one of the gbm_surface's buffers, made the first time
  // the buffer is presented and kept until gbm destroys the buffer.
  //
  // Not made and removed per frame. On vc4, removing the outgoing one in the
  // flip handler sometimes took a full refresh, which is likely the kernel's
  // blocking path for a framebuffer it still references; the rasterizer waits
  // on that handler at depth 1, and composited frames held at 30 fps (#913).
  // It also saves two ioctls a frame.
  uint32_t FbForBo(gbm_bo* bo) const;
  bool WaitForPendingFlip() const;
  // True unless IVI_DRM_RASTER_DRAIN=0 — the single source of truth for the
  // raster-thread drain decision, read by this backend's WaitForPendingFlip
  // and by the nvidia-drm cursor-staging heuristic. DrmCompositor's waiter is
  // drain-free by construction (it waits on the flag and never reads the fd),
  // so the knob does not reach it. Cached on first call.
  [[nodiscard]] static bool RasterDrainEnabled();
  // Per-flip-complete work for the legacy (non-compositor) path:
  // promote pending→current, drmModeRmFB the previous scanout, clear
  // flip_pending_, record frame stats. Called by UnifiedPageFlipHandler
  // when planes are not active.
  void OnLegacyFlipComplete();
  // IFlipSink: this backend armed a legacy Present() page flip and registered
  // itself as the flip's user_data. Routes to the legacy completion.
  void OnFlipEvent(unsigned int sequence,
                   unsigned int tv_sec,
                   unsigned int tv_usec) override;
  // Return the vsync baton stamped with a flip's scanout time. Called by the
  // vsync-driving output (this backend for legacy, or its primary compositor)
  // from a PAGE_FLIP_EVENT. Secondary outputs do not call this — one
  // engine has one vsync source.
  void DeliverVsyncFromFlip(unsigned int tv_sec, unsigned int tv_usec);

  /// Hands Flutter the vsync held for the next vblank now, if one is.
  bool AnswerHeldVsync() { return vsync_.AnswerHeldRequest(); }
  /// Starts no frame on the next vblank.
  void SkipNextVblank() { vsync_.SkipNextVblank(); }
  // FlutterProjectArgs.vsync_callback trampoline. Resolves the
  // FlutterDesktopEngineState user_data back to this backend + the
  // engine handle, then forwards to SetVsyncBaton.
  static void VsyncTrampoline(void* user_data, intptr_t baton);

  DrmConfig cfg_;
  homescreen::DrmSession* session_ = nullptr;
  // What this backend installed on session_, removed when it goes.
  std::vector<uint64_t> session_handlers_;
  // Device-context (non-owning). Used for cross-view plane reservation on the
  // shared card.
  DrmDisplay* drm_display_ = nullptr;

  // The shared card (opened + held at master by DrmDisplay::SharedDevice).
  // Non-owning: the device-context owns it and outlives this backend, so the
  // backend neither takes master nor closes the fd.
  drm::Device* drm_dev_ = nullptr;
  uint32_t connector_id_ = 0;
  std::optional<std::string> bound_connector_name_{};
  // The bound connector's physical size, millimeters (0 = unknown).
  uint32_t connector_mm_width_ = 0;
  uint32_t connector_mm_height_ = 0;
  uint32_t crtc_id_ = 0;
  uint32_t crtc_index_ = 0;
  drmModeModeInfo mode_{};
  // Framebuffer dimensions. Equal to mode_ dimensions when cfg_.width/
  // cfg_.height are unset; equal to cfg_ values when set (framed mode).
  // Populated in InitDrm after mode selection.
  uint32_t fb_w_ = 0;
  uint32_t fb_h_ = 0;
  // What Flutter renders at (width()/height()). fb_w_/fb_h_ unless a rotation
  // is set; see ExtentsForMode.
  uint32_t render_w_ = 0;
  uint32_t render_h_ = 0;
  drmModeCrtc* saved_crtc_ = nullptr;

  // Populated by DriverProbe::Resolve() inside Create(). Non-null for the
  // lifetime of the backend. unique_ptr so driver_probe.h isn't needed in
  // this header.
  std::unique_ptr<homescreen::driver_probe::Resolved> resolved_{};

  // GBM
  gbm_device* gbm_device_ = nullptr;
  gbm_surface* gbm_surface_ = nullptr;
  gbm_bo* current_bo_ = nullptr;
  uint32_t current_fb_ = 0;
  gbm_bo* pending_bo_ = nullptr;
  uint32_t pending_fb_ = 0;
  // Counted by FbForBo, for tests. Raster thread only.
  mutable uint64_t framebuffers_made_ = 0;
  // Which Present() the pending and queued flips came from, so the flip that
  // completes can be matched to the frame its presentation reports belong to.
  // Same threading as pending_fb_ / queued_fb_.
  uint64_t pending_serial_ = 0;
  uint64_t queued_serial_ = 0;
  uint64_t present_serial_ = 0;
  // What the last Present() did with its frame; raster thread.
  uint64_t last_present_serial_ = 0;
  bool last_present_immediate_ = false;

  /// Counts commits that carried new content, which `flip #N handled` does not:
  /// that one is the vblank event and fires whether or not a buffer reached the
  /// kernel, so it reads the mode rate on a stalled producer. Called from every
  /// commit point on both present paths -- Present() here, and the compositor's
  /// atomic paths via CommitPresentation -- so a frame is counted once
  /// whichever path took it.
  ///
  /// The EGL counterpart to `[VulkanDrmBackend] presented frame N`, on the same
  /// terms: the first frames at info, a heartbeat at debug that release builds
  /// drop. IVI_DRM_PRESENT_COUNT=1 asks for the heartbeat in any build, which
  /// is what makes a board-class rate measurable on a release build -- the
  /// Vulkan side has no such request and cannot be measured on one.
  void LogPresentedFrame();
  uint64_t presented_frame_ = 0;
  // Atomic so the asio flip monitor (writes false on completion via
  // UnifiedPageFlipHandler → OnLegacyFlipComplete) and the rasterizer
  // thread (reads in WaitForPendingFlip; writes true when queuing the
  // next flip in Present) don't race. Same justification on the
  // compositor's mirror.
  std::atomic<bool> flip_pending_{false};

  // ResetPlanesOnNextFlip's request; raster thread.
  uint32_t reset_primary_ = 0;
  std::vector<uint32_t> reset_overlays_;
  bool planes_handed_back_ = false;
  // The flip that carries it: an atomic commit in place of drmModePageFlip,
  // with the same flip event. 0 or an errno, like drmModePageFlip.
  int FlipResettingPlanes(uint32_t fb);
  // Flip @p fb onto @p primary with an atomic commit, turning @p overlays_off
  // off in the same commit. Returns 0 or an errno.
  int FlipAtomically(uint32_t fb,
                     uint32_t primary,
                     const std::vector<uint32_t>& overlays_off);
  // The primary plane once a GL frame has flipped atomically, else 0. From
  // then on every GL frame flips atomically: some drivers refuse a legacy page
  // flip on a CRTC that atomic commits have driven (EBUSY with nothing
  // pending), which loses the frame and stalls the platform views waiting on
  // it.
  uint32_t atomic_primary_ = 0;

  // Set by OnSessionPaused / cleared by OnSessionResumed (libseat VT switch).
  // While paused, scanout is revoked and page flips never complete, so GBM
  // buffers never free — Present() must skip eglSwapBuffers or it blocks
  // forever in gbm_surface_get_free_buffer, wedging the rasterizer thread and
  // hanging teardown. Mirrors DrmCompositor's own paused_ gate.
  std::atomic<bool> session_paused_{false};

  // One-shot latch so the lease-revocation notice is logged once, not once per
  // frame. The gate itself lives in cfg_.lease_revoked.
  std::atomic<bool> lease_revoked_logged_{false};

  // Same shape, for the modifier the scanout buffer actually came back with.
  // The per-framebuffer line below it is debug and gated on --debug-backend;
  // this one says once, at info, what was negotiated -- which is the question
  // asked of a board whose planes advertise only one modifier.
  mutable std::atomic<bool> scanout_modifier_logged_{false};

  // EGL
  EGLDisplay egl_display_ = EGL_NO_DISPLAY;
  EGLConfig egl_config_ = nullptr;
  EGLContext egl_context_ = EGL_NO_CONTEXT;
  EGLContext egl_resource_context_ = EGL_NO_CONTEXT;
  EGLContext egl_texture_context_ = EGL_NO_CONTEXT;
  EGLSurface egl_surface_ = EGL_NO_SURFACE;
  // Nothing has drawn to egl_surface_, nor is expected to.
  bool window_unused_ = false;

  // Release a queued depth-2 frame that will never reach the CRTC (teardown,
  // or a VT switch-out whose flip completion never arrives).
  void DropQueuedFlip();

  // Depth-2 present queue: a frame that is swapped, locked and has an FB, but
  // could not be flipped because the previous flip was still in flight.
  // Written by the raster thread in Present(), read and cleared by the
  // flip-complete handler on the platform thread, so both sides take the
  // mutex. Null when nothing is queued, which is the only state depth 1 ever
  // sees.
  std::mutex deferred_destroy_mu_;
  std::vector<std::function<void()>> deferred_destroys_;

  std::mutex queued_flip_mutex_;
  gbm_bo* queued_bo_ = nullptr;
  uint32_t queued_fb_ = 0;

  bool mode_set_ = false;

  // Extent change latched by OnOutputReconfigured (platform thread) for the
  // raster thread to apply. The atomic is the per-present fast path; the mutex
  // guards the mode -- too big to publish atomically -- and the handler, whose
  // installation races the first present.
  // mutable: PhysicalSize() reads the queued mode.
  mutable std::mutex pending_extent_mu_;
  std::optional<drmModeModeInfo> pending_extent_mode_;
  // The render size asked for: the config's, or the app's (RequestRenderSize),
  // and whether that has changed since the raster thread last adopted it.
  std::optional<uint32_t> size_w_;
  std::optional<uint32_t> size_h_;
  bool size_change_pending_ = false;
  std::function<void()> extent_adopted_;
  std::atomic<bool> extent_change_pending_{false};

  // Shared baton park/drain/marshal (#10 vsync fold). DRM's two source-state
  // inputs are dynamic — the legacy flip latch vs. the active compositor's flip
  // latch for IsSourcePending(), and mode_.vrefresh for the refresh period — so
  // we subclass and override the two hooks to read live backend state rather
  // than driving the base's SetSourcePending/SetPeriodNs setters. A nested
  // class so the overrides can reach DrmBackend's private members directly; the
  // bodies live in the .cc where DrmCompositor is a complete type.
  class DrmVsyncProvider final : public ivi::IVsyncProvider {
   public:
    explicit DrmVsyncProvider(DrmBackend* backend) : backend_(backend) {}

   protected:
    [[nodiscard]] bool IsSourcePending() const override;
    [[nodiscard]] bool StartsOverLatePresent() const override;
    [[nodiscard]] uint32_t PeriodNs() const override;

   private:
    DrmBackend* backend_;
  };
  DrmVsyncProvider vsync_{this};

  // FlutterEngine handle. Installed by FlutterView via SetEngineHandle
  // after Engine::Run; also updated defensively by SetVsyncBaton so the
  // vsync_callback path stays consistent. Read by OnSessionResumed and
  // by the PageFlipHandlers when returning vsync batons.
  std::atomic<FLUTTER_API_SYMBOL(FlutterEngine)> engine_handle_{nullptr};
  // Platform task runner used by PostOnVsync to marshal OnVsync calls
  // back to the FlutterEngineRun thread. nullptr until FlutterView
  // wires it after Engine::Run; PostOnVsync no-ops in that window.
  std::atomic<TaskRunner*> platform_task_runner_{nullptr};

  // Frame stats — only active when cfg_.debug_backend is set. Accessed
  // from the rasterizer thread only (Present / PageFlipHandler), so no
  // atomics.
  uint64_t flip_submit_ns_{0};
  uint32_t frame_count_{0};
  uint64_t fps_epoch_ns_{0};
  // Per-second FPS line, active only under cfg_.debug_backend. The unified
  // cadence profile (IVI_VSYNC_PROFILE, "[DrmVsync]") now lives in vsync_,
  // recorded on every page flip via DeliverVsync.
  void RecordFlipComplete();

#if defined(UNIT_TEST)
 public:
  /// Count of legacy flip completions handled, so a test can tell when the
  /// reader thread has dispatched a specific flip. Written by the reader,
  /// read by the test.
  [[nodiscard]] uint64_t FlipsHandledForTest() const { return stall_->flips(); }
  // How many framebuffers FbForBo has made.
  [[nodiscard]] uint64_t FramebuffersMadeForTest() const {
    return framebuffers_made_;
  }

  /// Runs on the raster thread immediately after a legacy flip ioctl returns
  /// successfully, while the flip is in flight -- the window in which the
  /// completion may be dispatched. A test blocks here to force that order and
  /// prove the latch survives it. Never set outside tests.
  std::function<void()> on_commit_returned_;

  /// The provider whose baton the latch gates, so a test can submit one and
  /// see whether it came back.
  [[nodiscard]] ivi::IVsyncProvider& VsyncForTest() { return vsync_; }

  /// True while a legacy flip is in flight, i.e. the latch this series is
  /// about.
  /// Put the latch up without a commit, so a test can build the state the
  /// stall detector exists for: a flip that will never complete.
  void SetFlipPendingForTest(const bool pending) {
    flip_pending_.store(pending, std::memory_order_release);
  }
  /// One detector tick, without waiting out the real threshold.
  void CheckForStallForTest() { stall_->Tick(); }
  /// Stalls this backend recovered from.
  [[nodiscard]] uint64_t StallRecoveriesForTest() const {
    return stall_->recoveries();
  }

  [[nodiscard]] bool FlipPendingForTest() const {
    return flip_pending_.load(std::memory_order_acquire);
  }

#if !BUILD_COMPOSITOR
  /// The framebuffer the engine renders into when --drm-rotation is turned at
  /// present, built at the current render extent. 0 when nothing turns it
  /// there: no rotation, or the engine turns the picture itself. Call after
  /// GetRenderConfig, with the context current.
  [[nodiscard]] uint32_t TurnFramebufferForTest();
#endif
#if BUILD_COMPOSITOR
  /// The compositor scanning view @p view_id out: 0 is the primary, an
  /// AddOutput view its own. An unknown view gets the primary's.
  [[nodiscard]] DrmCompositor* CompositorForViewForTest(
      const int64_t view_id) const {
    return CompositorForView(view_id);
  }
#endif

 private:
#endif

#if BUILD_COMPOSITOR
  // Hands the engine the compositor's buffers as its root surface.
  void ConfigureRootSurface(FlutterOpenGLRendererConfig& gl);
  void ReleaseRootStore();
  FlutterCompositor LayerCompositorConfig();

  std::unique_ptr<DrmCompositor> compositor_{};
  // The root surface's state; raster thread only. Null with a compositor.
  struct RootSurface {
    FlutterCompositor compositor{};
    std::optional<FlutterBackingStore> store;  // the frame being drawn
    FlutterSize size{};
    homescreen::DamageSince damage;
    FlutterRect existing{};  // what populate_existing_damage points at
  };
  std::unique_ptr<RootSurface> root_;
  // view_id -> the compositor that scans that view out to its output.
  // Seeded {0 -> compositor_} (the implicit view on this backend's CRTC); App
  // registers additional views on sibling backends' compositors via
  // RegisterViewOutput. The present/backing-store callbacks route by view_id.
  std::unordered_map<int64_t, DrmCompositor*> view_outputs_;
  [[nodiscard]] DrmCompositor* CompositorForView(int64_t view_id) const;

  // Guards which compositor each view has, and the compositors of outputs on
  // another card while the raster thread is in one: that card is given up and
  // taken again (#1035) on the platform thread. Never held while calling the
  // session, whose pause and resume handlers take it.
  mutable std::mutex outputs_mu_;
  // Compositors whose card was given up, until the engine has collected their
  // stores. Freed on the raster thread, with the GL context. Under outputs_mu_.
  std::vector<std::unique_ptr<DrmCompositor>> retired_compositors_;
  void ReapRetiredCompositorsLocked();
  // Give up @p card if every output on it is gone.
  void ReleaseCardIfUnused(DrmOtherCard& card);

  // Additional outputs this backend drives for one engine: each owns a
  // compositor bound to its own CRTC, sharing this backend's EGL/GBM. Built by
  // AddOutput; destroyed with the backend.
  // Cards other than this one that additional outputs are on (#1004).
  // Declared before extra_outputs_ so they outlive the compositors on them.
  std::vector<std::unique_ptr<DrmOtherCard>> other_cards_;
  struct ExtraOutput {
    int64_t view_id;
    std::unique_ptr<DrmCompositor> compositor;
    // The extent the view renders at: the mode, turned by the rotation.
    uint32_t width;
    uint32_t height;
    std::string connector_name;
    uint32_t connector_id;
    int rotation;
    // The mode last handed to the compositor. The platform thread's copy: the
    // compositor's own output context is the raster thread's.
    drmModeModeInfo mode;
    // The connector's physical size, 0 when it reports none.
    uint32_t width_mm;
    uint32_t height_mm;
    // Its cursor: one of these, or neither with the cursor disabled. The
    // compositor refers to them, and is destroyed after.
#if HAVE_DRM_CURSOR
    std::unique_ptr<homescreen::DrmCursor> cursor{};
#endif
    std::unique_ptr<homescreen::GlCursor> gl_cursor{};
    // The mode asked for, read again when its connector changes. Empty is the
    // display's preferred one.
    std::string mode_spec{};
  };
  // A compositor for @p output on @p ctx, and the output's from now on; the one
  // it had is retired. Under outputs_mu_.
  void ReplaceCompositorLocked(ExtraOutput& output,
                               const DrmOutputContext& ctx,
                               bool unplugged);
  // Take the card of @p output again if it was given up, and set the output up
  // as AddOutput does. False when the card or its connector is not to be had.
  bool ReacquireCard(ExtraOutput& output);
  // Give @p output, just added, a cursor.
  void CreateCursorFor(ExtraOutput& output, const DrmOutputContext& out) const;
  [[nodiscard]] static ViewOutputSpec SpecFor(const ExtraOutput& o);
  // The physical size of the display now on @p output's connector. True when
  // it is another one.
  static bool TakePhysicalSize(ExtraOutput& output,
                               const drmModeConnector& connector);
  // The additional output on @p connector_name of @p device (empty: this
  // backend's card), or null.
  [[nodiscard]] ExtraOutput* FindAdditionalOutput(
      std::string_view connector_name,
      std::string_view device);
  std::vector<ExtraOutput> extra_outputs_;
  // CRTCs already claimed (primary + each AddOutput) so additional outputs pick
  // a distinct one. Seeded with the primary CRTC after InitDrm.
  std::vector<uint32_t> used_crtcs_;
  // @p card is the output's card, null for this one. @p mode_spec is
  // AddOutput's mode.
  bool ResolveOutputContext(const std::string& connector_name,
                            int rotation,
                            DrmOutputContext& out,
                            uint32_t& width_mm,
                            uint32_t& height_mm,
                            DrmOtherCard* card,
                            const std::string& mode_spec);
  // The open card at @p device, opening it the first time. Null when it
  // cannot be had.
  DrmOtherCard* OtherCardFor(const std::string& device);

#endif
#if HAVE_DRM_CURSOR
  std::unique_ptr<homescreen::DrmCursor> cursor_{};
#endif
  // Composited cursor fallback, created only when no HW cursor plane is
  // available (this display controller has none) and the cursor isn't
  // disabled. Drawn into FBO 0 each Present.
  std::unique_ptr<homescreen::GlCursor> gl_cursor_{};
#if !BUILD_COMPOSITOR
  // --drm-rotation with nothing to turn it but present (#848): the engine
  // renders upright into this one's framebuffer and Present() draws it turned
  // onto FBO 0. Null when the engine turns the picture itself, or there is no
  // rotation. See GetRenderConfig.
  std::unique_ptr<homescreen::GlTurn> gl_turn_{};
#endif
#if HAVE_DRM_CAPTURE
  std::unique_ptr<homescreen::DrmCapture> capture_;
  // Each additional output's CRTC, recorded by AddOutput before the engine
  // runs and read by the raster thread's capture; never changed after.
  std::vector<homescreen::DrmCapture::ExtraOutput> capture_extra_;
#endif

#if BUILD_HUD
  // Debug HUD (imgui GL), one per output: its own present intervals, and its
  // own imgui context, whose window is laid out for that output's size. View
  // 0's is drawn into FBO 0 before the swap on the GL-swap present path, or by
  // DrmCompositor into a frame it composites; an additional output's always by
  // its compositor. Raster thread only.
  struct HudOverlay {
    std::unique_ptr<ihs::hud::GlHud> hud;  // created on the first present
    bool init_failed{false};
    uint64_t last_present_ns{0};
    std::array<float, 60> interval_ms{};
    uint32_t interval_head{0};
    uint32_t interval_count{0};
    // Roll the interval window and produce this frame's stats; @p dt_s out.
    ihs::hud::HudStats NextStats(uint32_t vrefresh, float& dt_s);
  };
  std::map<int64_t, HudOverlay> huds_;  // by view id
  bool hud_enabled_{false};
  bool hud_checked_{false};
  // View @p view_id's overlay, created on first use. Null when the HUD is off
  // or cannot be had.
  HudOverlay* EnsureHud(int64_t view_id);
  // GL-swap path: draw the HUD into FBO 0 before the buffer swap.
  void MaybeRenderHud(const FlutterLayer** layers, size_t count);

 public:
  // Whether IVI_HUD or [view.hud] enable asks for the HUD.
  bool HudEnabled();
  // Render view @p view_id's HUD into an offscreen RGBA texture and return its
  // GL name (0 when disabled), so its DrmCompositor can composite it onto its
  // scanout buffer (with the same y-flip it uses for app layers).
  unsigned int RenderHudTexture(int64_t view_id,
                                uint32_t width,
                                uint32_t height,
                                uint32_t vrefresh);

 private:
#endif

 public:
  [[nodiscard]] homescreen::DrmCursor* drm_cursor() const {
#if HAVE_DRM_CURSOR
    return cursor_.get();
#else
    return nullptr;
#endif
  }

  // The composited cursor sink (nullptr when a HW cursor is in use or the
  // cursor is disabled). Defined out-of-line where GlCursor is complete.
  [[nodiscard]] homescreen::ICursorPositionSink* gl_cursor() const;

  // Called once per frame from both Present() (GL fallback) and
  // DrmCompositor::PresentLayers (plane path). Always defined so call
  // sites stay unconditional; when HAVE_DRM_CAPTURE is off (no Blend2D)
  // the body compiles to nothing.
  void MaybeCaptureSnapshot();
};
