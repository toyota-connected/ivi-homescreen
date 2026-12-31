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

#include "backend/drm_kms_egl/drm_backend.h"
#include "backend/common/egl_native_gbm.h"
#include "backend/common/flip_arm.h"
#include "display/drm_display.h"    // DrainReadyFlips from WaitForPendingFlip
#include "display/drm_mode_list.h"  // ConnectorTypeName, PrintDrmModes (shared)
#include "logging/logging.h"

#include <drm_fourcc.h>
#include <fcntl.h>
#include <linux/vt.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <type_traits>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "asio/post.hpp"

#include <drm-cxx/core/format.hpp>
#include <drm-cxx/core/property_store.hpp>
#include <drm-cxx/log.hpp>
#include "backend/drm_kms_egl/driver_probe.h"
#include "drm-cxx/src/modeset/atomic.hpp"

#include "backend/drm_kms_egl/drm_capture.h"
#include "backend/drm_kms_egl/drm_compositor.h"
#include "backend/drm_kms_egl/drm_cursor.h"
#include "backend/drm_kms_egl/drm_other_card.h"
#include "backend/drm_kms_egl/drm_session.h"
#include "backend/drm_kms_egl/gl_cursor.h"
#include "backend/drm_kms_egl/gl_state_guard.h"
#if !BUILD_COMPOSITOR
#include "backend/drm_kms_egl/gl_turn.h"
#endif
#include "backend/gl_process_resolver.h"
#if BUILD_HUD
#include "backend/hud/gl_hud.h"
#endif
#include "engine.h"
#include "engine_switches.h"
#include "logging.h"
#include "profiling/frame_profile.h"
#include "shell/platform/homescreen/flutter_desktop_engine_state.h"
#include "shell/platform/homescreen/flutter_desktop_texture_registrar.h"
#include "shell/platform/homescreen/flutter_desktop_view_controller_state.h"
#include "shutdown_guard.h"
#include "task_runner.h"

#if BUILD_COMPOSITOR
#include "view/compositor_surface_interface.h"
#endif
#include "view/display_rotation.h"

// The frame clock's hook has to be in the production build, not only in the
// unit tests: a hook a test can see and the shell cannot reports no clock, with
// nothing failing. Taking the member's address names the class that declares
// it, so this fails to compile when the override is missing here.
static_assert(!std::is_same_v<decltype(&DrmBackend::FrameClockSource),
                              decltype(&Backend::FrameClockSource)>,
              "DrmBackend must override FrameClockSource in every build");

namespace {

// EGL attribute arrays are selected per resolved primary format. All
// variants request WINDOW_BIT + ES2. R/G/B/A and depth sizes differ for
// RGB565 (5/6/5/0, depth 16) vs. 32-bit formats (8/8/8/{0|8}, depth 24).
// ALPHA_SIZE=8 is preferred for ARGB/ABGR primaries, so Flutter's blend
// operations land in a format matching the scanout BO.

constexpr std::array<EGLint, 15> kEglAttrs_8880_D24 = {{
    EGL_SURFACE_TYPE,
    EGL_WINDOW_BIT,
    EGL_RENDERABLE_TYPE,
    EGL_OPENGL_ES2_BIT,
    EGL_RED_SIZE,
    8,
    EGL_GREEN_SIZE,
    8,
    EGL_BLUE_SIZE,
    8,
    EGL_ALPHA_SIZE,
    0,
    EGL_DEPTH_SIZE,
    24,
    EGL_NONE,
}};
constexpr std::array<EGLint, 15> kEglAttrs_8888_D24 = {{
    EGL_SURFACE_TYPE,
    EGL_WINDOW_BIT,
    EGL_RENDERABLE_TYPE,
    EGL_OPENGL_ES2_BIT,
    EGL_RED_SIZE,
    8,
    EGL_GREEN_SIZE,
    8,
    EGL_BLUE_SIZE,
    8,
    EGL_ALPHA_SIZE,
    8,
    EGL_DEPTH_SIZE,
    24,
    EGL_NONE,
}};
constexpr std::array<EGLint, 15> kEglAttrs_5650_D16 = {{
    EGL_SURFACE_TYPE,
    EGL_WINDOW_BIT,
    EGL_RENDERABLE_TYPE,
    EGL_OPENGL_ES2_BIT,
    EGL_RED_SIZE,
    5,
    EGL_GREEN_SIZE,
    6,
    EGL_BLUE_SIZE,
    5,
    EGL_ALPHA_SIZE,
    0,
    EGL_DEPTH_SIZE,
    16,
    EGL_NONE,
}};

// Pick the EGL attribute array that matches the scanout primary format.
const EGLint* EglAttrsFor(const uint32_t fourcc) {
  switch (fourcc) {
    case GBM_FORMAT_ARGB8888:
    case GBM_FORMAT_ABGR8888:
      return kEglAttrs_8888_D24.data();
    case GBM_FORMAT_RGB565:
      return kEglAttrs_5650_D16.data();
    case GBM_FORMAT_XRGB8888:
    case GBM_FORMAT_XBGR8888:
    default:
      return kEglAttrs_8880_D24.data();
  }
}

// For scoring EGL configs against the resolved primary: XRGB/XBGR want
// alpha=0, ARGB/ABGR want alpha=8, RGB565 wants alpha=0.
EGLint PreferredAlphaFor(const uint32_t fourcc) {
  return (fourcc == GBM_FORMAT_ARGB8888 || fourcc == GBM_FORMAT_ABGR8888) ? 8
                                                                          : 0;
}

constexpr std::array<EGLint, 3> kEsContextAttribs = {{
    EGL_CONTEXT_CLIENT_VERSION,
    2,
    EGL_NONE,
}};

DrmBackend* BackendFromState(void* user_data) {
  const auto state = static_cast<FlutterDesktopEngineState*>(user_data);
  return reinterpret_cast<DrmBackend*>(
      state->view_controller->engine->GetBackend());
}

}  // namespace

std::unique_ptr<DrmBackend> DrmBackend::Create(const DrmConfig& cfg,
                                               homescreen::DrmSession* session,
                                               drm::Device* shared_device,
                                               DrmDisplay* display) {
  if (cfg.rotation != 0 && cfg.rotation != 90 && cfg.rotation != 180 &&
      cfg.rotation != 270) {
    ihs::log::error("[DrmBackend] --drm-rotation {} is not 0, 90, 180 or 270",
                    cfg.rotation);
    return nullptr;
  }
  std::unique_ptr<DrmBackend> backend(new DrmBackend(cfg, session));
  backend->drm_dev_ = shared_device;
  backend->drm_display_ = display;
  if (!backend->InitDrm()) {
    return nullptr;
  }

  // Observability-only hotplug handler: log every connector plug/unplug
  // uevent so field traces show display changes. No state mutation yet.
  if (session != nullptr) {
    const uint32_t our_connector = backend->connector_id_;
    backend->session_handlers_.push_back(session->AddHotplugHandler(
        [our_connector](const drm::display::HotplugEvent& e) {
          const std::string id_str = e.connector_id
                                         ? std::to_string(*e.connector_id)
                                         : std::string("<unspecified>");
          const bool ours = e.connector_id && *e.connector_id == our_connector;
          ihs::log::info(
              "[DrmBackend] hotplug: devnode={} connector_id={}{}",
              e.devnode.empty() ? std::string_view{"<unknown>"} : e.devnode,
              id_str, ours ? " (active connector)" : "");
        }));
  }

  // Resolve tristate knobs now — InitDrm has the CRTC selected and the
  // DRM caps set. The probe drives format choice in InitGbm below, so
  // this must happen before it.
  backend->resolved_ = std::make_unique<homescreen::driver_probe::Resolved>(
      homescreen::driver_probe::Resolve(backend->drm_dev_->fd(),
                                        backend->connector_id_,
                                        backend->crtc_id_, cfg));
  homescreen::driver_probe::LogResolved(*backend->resolved_);

  if (!backend->InitGbm() || !backend->InitEgl()) {
    return nullptr;
  }
#if BUILD_COMPOSITOR
  // Snapshot this backend's resolved output geometry into the compositor's
  // context (InitDrm above has selected connector/CRTC/mode). Additional
  // outputs get their own context + compositor sharing this backend's
  // EGL/GBM.
  backend->compositor_ = std::make_unique<DrmCompositor>(
      backend.get(),
      DrmOutputContext(
          backend->crtc_id_, backend->crtc_index_, backend->connector_id_,
          backend->mode_, backend->fb_w_, backend->fb_h_, &backend->resolved(),
          backend->cfg_.rotation, backend->render_w_, backend->render_h_));
  // The implicit view (id 0) scans out on this backend's own CRTC.
  backend->view_outputs_[0] = backend->compositor_.get();
  // Claim the primary CRTC so additional outputs (AddOutput) pick distinct
  // ones.
  backend->used_crtcs_.push_back(backend->crtc_id_);
#endif

  // HW cursor on the CRTC's cursor plane. Failure is non-fatal —
  // pointer events still flow to Flutter, just without a visible
  // sprite. Unless staged, it moves on its own from the seat dispatch
  // thread, through the legacy cursor ioctls the kernel runs as async
  // plane updates, so pointer motion never waits on or delays a flip.
#if HAVE_DRM_CURSOR
#if BUILD_COMPOSITOR
  // Decide whether to stage the cursor into the compositor's own atomic commit
  // or let it self-commit. On nvidia-drm a separate cursor commit on the CRTC
  // starves the compositor's PAGE_FLIP_EVENT (the cursor's blocking commit
  // swallows the pending flip's completion, freezing content on pointer
  // motion). On the legacy cursor path the moves are async plane updates
  // that wait for nothing, which beats staging, so kAuto (the default) stages
  // nvidia-drm here and, below, a cursor that commits atomically; yes/no
  // force the choice.
  //
  // The raster drain (IVI_DRM_RASTER_DRAIN, on by default) removes the very
  // PAGE_FLIP_EVENT starvation that made staging necessary on nvidia-drm: the
  // rasterizer drains the flip itself, so a self-committing cursor no longer
  // swallows the pending flip. So when the drain is active, kAuto self-commits
  // on nvidia-drm too (smooth, decoupled cursor — verified on Jetson). With the
  // drain disabled (=0), kAuto reverts to staging there.
  const bool stage_cursor =
      backend->cfg_.stage_cursor == drm_config::TriState::kYes ||
      (backend->cfg_.stage_cursor == drm_config::TriState::kAuto &&
       backend->resolved_->driver_name == "nvidia-drm" &&
       !RasterDrainEnabled());
#else
  const bool stage_cursor = false;
#endif
  if (backend->cfg_.disable_cursor) {
    ihs::log::info("[DrmBackend] HW cursor disabled (--disable-cursor)");
  } else {
    // The cursor plane is on the panel: it is placed over the picture as the
    // panel shows it, turned, and its sprite turned to match. The seat hands
    // it panel positions (DrmSeat::SetCursorRotation).
    const int rot = backend->cfg_.rotation;
    const bool swap = rot == 90 || rot == 270;
    backend->cursor_ = homescreen::DrmCursor::Create(
        *backend->drm_dev_, backend->crtc_id_, backend->connector_id_,
        backend->mode_, swap ? backend->render_h_ : backend->render_w_,
        swap ? backend->render_w_ : backend->render_h_, rot,
        backend->cfg_.cursor_theme,
        /*self_committing=*/!stage_cursor);
  }
#if BUILD_COMPOSITOR
  // Either way, reserve the cursor's plane so the scene allocator's
  // disable-unused pass doesn't toggle it off every commit (flicker on
  // motion) -- the legacy ioctls drive that plane too. plane_id()==0 (no
  // plane to name) is a no-op in the compositor.
  if (backend->cursor_ && backend->compositor_) {
    // Off the legacy path -- an overlay on a CRTC with no cursor plane, or
    // the cursor plane driven atomically (IVI_DRM_CURSOR=atomic) -- each
    // self-committed move is a blocking commit that takes the scanout's
    // vblanks (half its rate on vc4 with the pointer moving): staged too.
    if (stage_cursor ||
        (backend->cfg_.stage_cursor != drm_config::TriState::kNo &&
         backend->cursor_->commits_atomically())) {
      backend->cursor_->SetStagedMode(true);
      backend->compositor_->SetCursor(backend->cursor_.get());
    }
    backend->compositor_->ReserveCursorPlane(backend->cursor_->plane_id());
  }
#else
  // No compositor to stage into: a self-committing cursor on nvidia-drm
  // starves the legacy page flip on pointer motion. Drop the cursor on
  // that driver (other drivers keep the self-commit path).
  if (backend->cursor_ && backend->resolved_->driver_name == "nvidia-drm") {
    ihs::log::warn(
        "[DrmBackend] nvidia-drm without compositor: HW cursor disabled (no "
        "atomic commit to stage into)");
    backend->cursor_.reset();
  }
#endif
#endif

  // GL-composited cursor fallback: drawn into FBO 0 each Present, used when no
  // hardware cursor plane is active (HAVE_DRM_CURSOR off, no cursor plane, no
  // XCursor theme, or HW Create() returned null). Skipped under
  // --disable-cursor. Single-plane CRTCs (i.MX LCDIF, etc.) land here.
  {
    bool hw_cursor_active = false;
#if HAVE_DRM_CURSOR
    hw_cursor_active = (backend->cursor_ != nullptr);
#endif
    if (!hw_cursor_active && !backend->cfg_.disable_cursor) {
      backend->gl_cursor_ = std::make_unique<homescreen::GlCursor>();
      ihs::log::info(
          "[DrmBackend] no HW cursor plane active — using GL-composited "
          "cursor");
    }
  }

#if HAVE_DRM_CAPTURE
  backend->capture_ = homescreen::DrmCapture::Create();
#endif

  // Wire pause/resume lifecycle handlers now that the compositor exists.
  // The handlers fire on DrmSession's dispatch thread; both do only
  // atomic-flag work + (on resume) a single ScheduleFrame call — no
  // kernel ioctls — so the seat dispatch loop stays responsive.
  // DrmSeat installs its own pair separately (libinput suspend/resume).
  if (session != nullptr) {
    DrmBackend* raw = backend.get();
    backend->session_handlers_.push_back(
        session->AddPauseHandler([raw]() { raw->OnSessionPaused(); }));
    // The session can hold other cards (#968): resume on this one's.
    backend->session_handlers_.push_back(session->AddResumeHandler(
        [raw, path = cfg.drm_device](const std::string_view device,
                                     const int new_fd) {
          if (homescreen::DrmSession::SameDevice(device, path)) {
            raw->OnSessionResumed(new_fd);
          } else {
            // An output on another card comes back with that card (#1004).
            raw->ResumeOtherCard(device);
          }
        }));
  }

  return backend;
}

bool DrmBackend::ReconcileScanoutModifier(
    [[maybe_unused]] const uint32_t fourcc,
    [[maybe_unused]] uint64_t* const modifier) const {
#if BUILD_COMPOSITOR
  // Before Create finishes there is no plane table to consult, and a grant
  // that early has nothing to reconcile against.
  if (compositor_ != nullptr) {
    return compositor_->ReconcileScanoutModifier(fourcc, modifier);
  }
#endif
  return false;
}

void DrmBackend::MaybeCaptureSnapshot() {
#if HAVE_DRM_CAPTURE
  if (capture_ != nullptr && drm_dev_) {
    capture_->MaybeCapture(*drm_dev_, crtc_id_, capture_extra_);
  }
#endif
}

// Routes drm-cxx's internal diagnostics through the ivi-homescreen
// logger so they interleave correctly with the embedder's own output
// (and respect its level / sink config) instead of going to stderr via
// drm-cxx's default print sink.
//
// Installed once on first DrmBackend construction. The drm-cxx log
// sink is process-wide; re-installing on every ctor would be harmless
// but pointless.
namespace {
void InstallDrmCxxLogSink() {
  static std::once_flag once;
  std::call_once(once, []() {
    drm::set_log_sink([](const drm::LogLevel level, const std::string_view m) {
      switch (level) {
        case drm::LogLevel::Error:
          ihs::log::error("[drm-cxx] {}", m);
          break;
        case drm::LogLevel::Warn:
          ihs::log::warn("[drm-cxx] {}", m);
          break;
        case drm::LogLevel::Info:
          ihs::log::info("[drm-cxx] {}", m);
          break;
        case drm::LogLevel::Debug:
          ihs::log::debug("[drm-cxx] {}", m);
          break;
        case drm::LogLevel::Silent:
          break;
      }
    });
  });
}
}  // namespace

DrmBackend::DrmBackend(DrmConfig cfg, homescreen::DrmSession* session)
    : cfg_(std::move(cfg)), session_(session) {
  InstallDrmCxxLogSink();
  // Unified scanout-cadence profiling, shared var with the other backends.
  // Distinct from the cfg_.debug_backend per-second FPS line in
  // RecordFlipComplete(). Enabled() also honors the umbrella IVI_PROFILE.
  vsync_.EnableProfile(profiling::FrameProfile::Enabled("IVI_VSYNC_PROFILE"),
                       "DrmVsync");
  vsync_.SetPaceToVblank(ivi::IVsyncProvider::PaceEnabledByEnv());
  // Motion-to-photon (IVI_M2P_PROFILE): the flip path feeds RecordPresent and
  // DrmSeat feeds RecordInput, both marshaled onto the platform task runner.
  InitMotionToPhoton();
  BuildStallDetector();
  // Last: a flip reader may call it from here on.
  FlipSinks::Add(this);
}

homescreen::ICursorPositionSink* DrmBackend::gl_cursor() const {
  return gl_cursor_.get();
}

DrmBackend::~DrmBackend() {
  // First: the session can outlive this backend, and its handlers call in.
  if (session_ != nullptr) {
    for (const auto id : session_handlers_) {
      session_->RemoveHandler(id);
    }
  }
  // The vsync provider's session summary (IVI_VSYNC_PROFILE) is logged from
  // vsync_.Stop() in StopVsyncMonitor, which FlutterView calls before the
  // engine destructs.

  // Let any in-flight page flip land so we don't free a BO still being
  // scanned out. Drop the depth-2 queue first: its completion handler would
  // otherwise commit a frame while we are tearing the surface down.
  DropQueuedFlip();
  (void)WaitForPendingFlip();
  // Before the compositors and the stall detector its handler uses go. Waits
  // out a handler still running: it clears the flag above partway through.
  FlipSinks::Remove(this);

  // Release the GL-composited cursor's GL objects while the context is current.
  if (gl_cursor_ && egl_display_ != EGL_NO_DISPLAY &&
      egl_context_ != EGL_NO_CONTEXT) {
    MakeCurrent();
    gl_cursor_->Destroy();
  }
  gl_cursor_.reset();

#if !BUILD_COMPOSITOR
  if (gl_turn_ && egl_display_ != EGL_NO_DISPLAY &&
      egl_context_ != EGL_NO_CONTEXT) {
    MakeCurrent();
    gl_turn_->Destroy();
  }
  gl_turn_.reset();
#endif

#if BUILD_HUD
  // Free the HUDs' GL objects while the context is current.
  if (!huds_.empty() && egl_display_ != EGL_NO_DISPLAY &&
      egl_context_ != EGL_NO_CONTEXT) {
    MakeCurrent();
  }
  huds_.clear();
#endif

#if BUILD_COMPOSITOR
  // Release compositor GL resources while the context is still current: the
  // additional outputs' too, which hold buffers of their own. Left to member
  // destruction they would outlive the EGL display torn down below.
  if (egl_display_ != EGL_NO_DISPLAY && egl_context_ != EGL_NO_CONTEXT) {
    MakeCurrent();
  }
  // Another card's reader first: an event it is dispatching names one of the
  // compositors cleared below.
  for (const auto& card : other_cards_) {
    card->StopFlipReader();
  }
  for (const auto& extra : extra_outputs_) {
    if (extra.gl_cursor) {
      extra.gl_cursor->Destroy();
    }
    view_outputs_.erase(extra.view_id);
  }
  extra_outputs_.clear();
  retired_compositors_.clear();
  ReleaseRootStore();
  compositor_.reset();
  other_cards_.clear();
#endif

  // Platform-view frees no present ran, while the context is current.
  if (egl_display_ != EGL_NO_DISPLAY && egl_context_ != EGL_NO_CONTEXT) {
    MakeCurrent();
    RunDeferredDestroys();
  }

  // Asked before eglTerminate, which is the last moment it can be.
  const bool egl_destroys_gbm_device =
      ihs::egl::DestroysGbmDeviceAtExit(egl_display_);

  if (egl_display_ != EGL_NO_DISPLAY) {
    eglMakeCurrent(egl_display_, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);
    if (egl_surface_ != EGL_NO_SURFACE) {
      eglDestroySurface(egl_display_, egl_surface_);
    }
    if (egl_texture_context_ != EGL_NO_CONTEXT) {
      eglDestroyContext(egl_display_, egl_texture_context_);
    }
    if (egl_resource_context_ != EGL_NO_CONTEXT) {
      eglDestroyContext(egl_display_, egl_resource_context_);
    }
    if (egl_context_ != EGL_NO_CONTEXT) {
      eglDestroyContext(egl_display_, egl_context_);
    }
    eglTerminate(egl_display_);
  }

  if (drm_dev_ && saved_crtc_) {
    drmModeSetCrtc(drm_dev_->fd(), saved_crtc_->crtc_id, saved_crtc_->buffer_id,
                   saved_crtc_->x, saved_crtc_->y, &connector_id_, 1,
                   &saved_crtc_->mode);
    drmModeFreeCrtc(saved_crtc_);
  }

  // The framebuffers belong to the buffers (see FbForBo), and go when
  // gbm_surface_destroy destroys them.
  if (pending_bo_) {
    gbm_surface_release_buffer(gbm_surface_, pending_bo_);
  }
  if (current_bo_) {
    gbm_surface_release_buffer(gbm_surface_, current_bo_);
  }
  if (gbm_surface_) {
    gbm_surface_destroy(gbm_surface_);
  }
  if (gbm_device_) {
    if (egl_destroys_gbm_device) {
      // This EGL destroys the device itself when the process exits. Destroying
      // it here too has that write into freed memory.
      ihs::log::debug(
          "[DrmBackend] leaving the GBM device to EGL, which destroys it at "
          "exit");
    } else {
      gbm_device_destroy(gbm_device_);
    }
  }

  // The shared card + master are owned by DrmDisplay (the device-context),
  // which outlives this backend and drops master / closes the fd on its own
  // teardown. The backend holds only a non-owning pointer.
}

namespace {

struct ModeSpec {
  uint32_t width{0};
  uint32_t height{0};
  uint32_t refresh{0};  // whole Hz, as drmModeModeInfo::vrefresh
};

// nullopt when @p spec is not in "<W>x<H>@<R>" form.
std::optional<ModeSpec> ParseModeSpec(const std::string& spec) {
  // Parse "<W>x<H>@<R>" via strtoul so we catch overflow and trailing
  // garbage; sscanf("%u...") silently wraps on out-of-range input
  // (cert-err34-c). Each segment must be a non-zero unsigned int that
  // fits in uint32_t and is followed by the expected delimiter.
  const auto parse_u32 = [](const char* p, char sep, uint32_t& out,
                            const char*& next) -> bool {
    errno = 0;
    char* end = nullptr;
    const unsigned long v = std::strtoul(p, &end, 10);
    if (end == p || errno == ERANGE || v == 0 ||
        v > std::numeric_limits<uint32_t>::max() || *end != sep) {
      return false;
    }
    out = static_cast<uint32_t>(v);
    next = end + 1;  // skip the separator
    return true;
  };

  ModeSpec want;
  const char* p = spec.c_str();
  const char* p2 = nullptr;
  const char* p3 = nullptr;
  char* end = nullptr;
  bool ok =
      parse_u32(p, 'x', want.width, p2) && parse_u32(p2, '@', want.height, p3);
  if (ok) {
    errno = 0;
    const unsigned long r = std::strtoul(p3, &end, 10);
    ok = end != p3 && errno != ERANGE && r != 0 &&
         r <= std::numeric_limits<uint32_t>::max() && *end == '\0';
    if (ok) {
      want.refresh = static_cast<uint32_t>(r);
    }
  }
  return ok ? std::optional(want) : std::nullopt;
}

std::optional<drmModeModeInfo> FindMode(const drmModeConnector* connector,
                                        const ModeSpec& want) {
  for (int i = 0; i < connector->count_modes; ++i) {
    const auto& m = connector->modes[i];
    if (m.hdisplay == want.width && m.vdisplay == want.height &&
        m.vrefresh == want.refresh) {
      return m;
    }
  }
  return std::nullopt;
}

}  // namespace

// Pick the mode to drive @p connector with: the --drm-mode spec when one is
// set, else the connector's preferred mode, else its first. @p label names the
// connector in the error messages.
//
// Extracted from InitDrm so a reconfigure can re-run it (#765). It reports
// through the return value rather than assigning mode_, because the caller owns
// both the DRM resources to unwind and the decision about what "no mode"
// means: fatal at startup, a refusal to change on a re-resolve.
std::optional<drmModeModeInfo> DrmBackend::SelectMode(
    const drmModeConnector* connector,
    const std::string_view label) const {
  if (connector == nullptr || connector->count_modes <= 0) {
    return std::nullopt;
  }

  if (!cfg_.mode_spec.has_value()) {
    for (int i = 0; i < connector->count_modes; ++i) {
      if ((connector->modes[i].type & DRM_MODE_TYPE_PREFERRED) != 0) {
        return connector->modes[i];
      }
    }
    return connector->modes[0];
  }

  const auto wanted = ParseModeSpec(*cfg_.mode_spec);
  if (!wanted) {
    ihs::log::error(
        "[DrmBackend] --drm-mode='{}' is not in '<W>x<H>@<R>' form "
        "(e.g. 1920x1080@120)",
        *cfg_.mode_spec);
    return std::nullopt;
  }
  if (const auto mode = FindMode(connector, *wanted)) {
    return mode;
  }
  ihs::log::error(
      "[DrmBackend] --drm-mode='{}' not available on connector {}; run "
      "--drm-list-modes for the supported list",
      *cfg_.mode_spec, label);
  return std::nullopt;
}

bool DrmBackend::InitDrm() {
  // The card is opened and held at master by the device-context
  // (DrmDisplay::SharedDevice); Create stored the non-owning pointer. The
  // backend neither opens the device nor takes master -- one card, one master,
  // shared by every view that scans out to it.
  if (drm_dev_ == nullptr) {
    ihs::log::error("[DrmBackend] no shared DRM device provided");
    return false;
  }

  if (drmSetClientCap(drm_dev_->fd(), DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) !=
      0) {
    ihs::log::warn("[DrmBackend] DRM_CLIENT_CAP_UNIVERSAL_PLANES unsupported");
  }
  if (drmSetClientCap(drm_dev_->fd(), DRM_CLIENT_CAP_ATOMIC, 1) != 0) {
    ihs::log::warn("[DrmBackend] DRM_CLIENT_CAP_ATOMIC unsupported");
  }

  drmModeRes* res = drmModeGetResources(drm_dev_->fd());
  if (!res) {
    ihs::log::error("[DrmBackend] drmModeGetResources failed: {}",
                    std::strerror(errno));
    return false;
  }

  // Preference order for auto-pick: internal panels first, then cable-out,
  // VGA last. Copied from drm-cxx examples/common/select_connector.hpp's
  // k_main_rank — keeping it inline so the shell doesn't take a dependency
  // on the examples/ tree.
  static constexpr std::array<uint32_t, 11> kConnectorRank = {{
      DRM_MODE_CONNECTOR_eDP,
      DRM_MODE_CONNECTOR_LVDS,
      DRM_MODE_CONNECTOR_DSI,
      DRM_MODE_CONNECTOR_DPI,
      DRM_MODE_CONNECTOR_HDMIA,
      DRM_MODE_CONNECTOR_HDMIB,
      DRM_MODE_CONNECTOR_DisplayPort,
      DRM_MODE_CONNECTOR_DVID,
      DRM_MODE_CONNECTOR_DVII,
      DRM_MODE_CONNECTOR_DVIA,
      DRM_MODE_CONNECTOR_VGA,
  }};
  // Use the local ConnectorTypeName() helper (not libdrm's) so the
  // matched name is byte-identical to what --drm-list-modes prints.
  // libdrm's drmModeGetConnectorTypeName can also return NULL for
  // unknown types — std::string(NULL) is UB.
  const auto connector_name = [](const drmModeConnector* c) {
    return std::string(ConnectorTypeName(c->connector_type)) + "-" +
           std::to_string(c->connector_type_id);
  };

  // Collect every eligible connector (CONNECTED + has modes); free the
  // rest as we walk. We deliberately don't require encoder_id != 0 —
  // the CRTC-selection step below walks connector->encoders[] when the
  // current encoder is missing (hotplug or some ARM/i915 paths).
  std::vector<drmModeConnector*> eligible;
  eligible.reserve(static_cast<size_t>(res->count_connectors));
  for (int i = 0; i < res->count_connectors; ++i) {
    drmModeConnector* c =
        drmModeGetConnector(drm_dev_->fd(), res->connectors[i]);
    if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
      eligible.push_back(c);
    } else {
      drmModeFreeConnector(c);
    }
  }

  drmModeConnector* connector = nullptr;
  std::string pick_reason;
  if (cfg_.lease_connector_id != 0) {
    // A lease decides the connector for us, so this outranks both the name pin
    // and the rank heuristic below. Failing here rather than falling back:
    // every other connector on this fd is one we do not hold.
    for (drmModeConnector* c : eligible) {
      if (c->connector_id == cfg_.lease_connector_id) {
        connector = c;
        pick_reason = "lease";
        break;
      }
    }
    if (connector == nullptr) {
      ihs::log::error(
          "[DrmBackend] leased connector id {} is not eligible (absent, "
          "disconnected, or no modes); eligible connectors on this lease fd:",
          cfg_.lease_connector_id);
      for (drmModeConnector* c : eligible) {
        ihs::log::error("[DrmBackend]   {} (id {})", connector_name(c),
                        c->connector_id);
      }
      for (drmModeConnector* c : eligible) {
        drmModeFreeConnector(c);
      }
      drmModeFreeResources(res);
      return false;
    }
    if (cfg_.connector_name.has_value()) {
      // Both set means --drm-connector was given alongside a lease. The lease
      // wins; say so rather than silently ignoring the operator's pin.
      ihs::log::warn(
          "[DrmBackend] --drm-connector={} ignored: this is a leased device "
          "and the compositor leased connector {} ({}). Use --lease-connector "
          "to influence which connector is requested.",
          *cfg_.connector_name, cfg_.lease_connector_id,
          connector_name(connector));
    }
  } else if (cfg_.connector_name.has_value()) {
    const std::string& want = *cfg_.connector_name;
    for (drmModeConnector* c : eligible) {
      if (connector_name(c) == want) {
        connector = c;
        pick_reason = "user pin (--drm-connector)";
        break;
      }
    }
    if (!connector) {
      ihs::log::error(
          "[DrmBackend] --drm-connector={} not found among eligible "
          "connectors; available:",
          want);
      for (drmModeConnector* c : eligible) {
        ihs::log::error("[DrmBackend]   {}", connector_name(c));
      }
      for (drmModeConnector* c : eligible) {
        drmModeFreeConnector(c);
      }
      drmModeFreeResources(res);
      return false;
    }
  } else {
    for (const uint32_t want_type : kConnectorRank) {
      for (drmModeConnector* c : eligible) {
        if (c->connector_type == want_type) {
          connector = c;
          pick_reason = "rank";
          break;
        }
      }
      if (connector != nullptr) {
        break;
      }
    }
    if (!connector && !eligible.empty()) {
      connector = eligible.front();
      pick_reason = "first-eligible (no rank match)";
    }
  }

  if (!connector) {
    ihs::log::error("[DrmBackend] no connected connector found");
    drmModeFreeResources(res);
    return false;
  }
  for (drmModeConnector* c : eligible) {
    if (c != connector) {
      drmModeFreeConnector(c);
    }
  }
  ihs::log::info("[DrmBackend] picked connector {} via {}",
                 connector_name(connector), pick_reason);
  connector_id_ = connector->connector_id;
  // Record the name, not just the id: a hotplug listener diffs against output
  // names, and this is the one place that knows which connector was actually
  // programmed -- including when pick_reason was the rank heuristic rather
  // than anything the config asked for.
  bound_connector_name_ = connector_name(connector);
  connector_mm_width_ = connector->mmWidth;
  connector_mm_height_ = connector->mmHeight;

  // Default: drive the display at its preferred/native mode. Picking a
  // smaller mode to match a requested FB size is worse on almost every
  // axis — blurry on LCDs, worse backlight uniformity on some panels,
  // and on some connectors the mode list doesn't contain an exact match.
  // If the user specified a (smaller) FB size, we keep the preferred
  // mode for the CRTC and letterbox the requested FB inside it (see
  // fb_w_/fb_h_ below).
  //
  // Override: cfg_.mode_spec (--drm-mode=<W>x<H>@<R>) overrides the
  // preferred-mode pick. Useful for high-refresh validation when the
  // panel reports a lower refresh as preferred (e.g. 2560x1440@60Hz
  // preferred on a panel that also offers 1920x1080@120Hz).
  const auto picked = SelectMode(connector, connector_name(connector));
  if (!picked.has_value()) {
    drmModeFreeConnector(connector);
    drmModeFreeResources(res);
    return false;
  }
  mode_ = *picked;
  if (cfg_.mode_spec.has_value()) {
    ihs::log::info("[DrmBackend] mode override: {}x{}@{}Hz (--drm-mode)",
                   mode_.hdisplay, mode_.vdisplay, mode_.vrefresh);
  }

  // Framebuffer size: explicit request wins; otherwise full-screen.
  size_w_ = cfg_.width;
  size_h_ = cfg_.height;
  const Extents ext =
      ExtentsForMode(cfg_.width, cfg_.height, cfg_.rotation, mode_);
  fb_w_ = ext.fb_w;
  fb_h_ = ext.fb_h;
  render_w_ = ext.render_w;
  render_h_ = ext.render_h;

  drmModeEncoder* enc = nullptr;
  if (connector->encoder_id) {
    enc = drmModeGetEncoder(drm_dev_->fd(), connector->encoder_id);
  }
  if (enc && enc->crtc_id) {
    crtc_id_ = enc->crtc_id;
  } else {
    for (int e = 0; e < connector->count_encoders && !crtc_id_; ++e) {
      drmModeEncoder* candidate =
          drmModeGetEncoder(drm_dev_->fd(), connector->encoders[e]);
      if (!candidate) {
        continue;
      }
      for (int c = 0; c < res->count_crtcs; ++c) {
        if (candidate->possible_crtcs & (1u << c)) {
          crtc_id_ = res->crtcs[c];
          crtc_index_ = static_cast<uint32_t>(c);
          break;
        }
      }
      drmModeFreeEncoder(candidate);
    }
  }
  if (enc) {
    for (int c = 0; c < res->count_crtcs; ++c) {
      if (res->crtcs[c] == crtc_id_) {
        crtc_index_ = static_cast<uint32_t>(c);
        break;
      }
    }
    drmModeFreeEncoder(enc);
  }

  if (!crtc_id_) {
    ihs::log::error("[DrmBackend] no CRTC available for connector {}",
                    connector_id_);
    drmModeFreeConnector(connector);
    drmModeFreeResources(res);
    return false;
  }

  saved_crtc_ = drmModeGetCrtc(drm_dev_->fd(), crtc_id_);

  if (fb_w_ == mode_.hdisplay && fb_h_ == mode_.vdisplay) {
    ihs::log::info("[DrmBackend] connector={} crtc={} mode={}x{}@{}Hz",
                   connector_id_, crtc_id_, mode_.hdisplay, mode_.vdisplay,
                   mode_.vrefresh);
  } else {
    ihs::log::info(
        "[DrmBackend] connector={} crtc={} mode={}x{}@{}Hz fb={}x{} "
        "(letterboxed)",
        connector_id_, crtc_id_, mode_.hdisplay, mode_.vdisplay, mode_.vrefresh,
        fb_w_, fb_h_);
  }

  drmModeFreeConnector(connector);
  drmModeFreeResources(res);
  return true;
}

namespace {

// Walk the primary plane's IN_FORMATS blob and collect every modifier
// the kernel advertises for `fourcc`. Returns an empty vector when the
// blob is missing or `fourcc` isn't listed — the legacy API path then
// takes over. The IN_FORMATS layout uses a 64-format bitmask per
// drm_format_modifier entry; that's the `(formats >> (idx - offset))`
// shift the kernel uses internally.
std::vector<uint64_t> QueryPlaneModifiers(const int drm_fd,
                                          const uint32_t plane_id,
                                          const uint32_t fourcc) {
  std::vector<uint64_t> out;
  drmModeObjectProperties* props =
      drmModeObjectGetProperties(drm_fd, plane_id, DRM_MODE_OBJECT_PLANE);
  if (props == nullptr) {
    return out;
  }
  uint32_t blob_id = 0;
  for (uint32_t i = 0; i < props->count_props && blob_id == 0; ++i) {
    if (drmModePropertyRes* p = drmModeGetProperty(drm_fd, props->props[i])) {
      if (std::string_view(p->name) == "IN_FORMATS") {
        blob_id = static_cast<uint32_t>(props->prop_values[i]);
      }
      drmModeFreeProperty(p);
    }
  }
  drmModeFreeObjectProperties(props);
  if (blob_id == 0) {
    return out;
  }
  drmModePropertyBlobRes* blob = drmModeGetPropertyBlob(drm_fd, blob_id);
  if (blob == nullptr || blob->data == nullptr) {
    if (blob != nullptr) {
      drmModeFreePropertyBlob(blob);
    }
    return out;
  }
  const auto* hdr = static_cast<const drm_format_modifier_blob*>(blob->data);
  const auto* fmts = reinterpret_cast<const uint32_t*>(
      static_cast<const char*>(blob->data) + hdr->formats_offset);
  const auto* mods = reinterpret_cast<const drm_format_modifier*>(
      static_cast<const char*>(blob->data) + hdr->modifiers_offset);
  uint32_t fmt_idx = UINT32_MAX;
  for (uint32_t i = 0; i < hdr->count_formats; ++i) {
    if (fmts[i] == fourcc) {
      fmt_idx = i;
      break;
    }
  }
  if (fmt_idx != UINT32_MAX) {
    for (uint32_t i = 0; i < hdr->count_modifiers; ++i) {
      if (fmt_idx < mods[i].offset || fmt_idx >= mods[i].offset + 64) {
        continue;
      }
      if (mods[i].formats & (1ULL << (fmt_idx - mods[i].offset))) {
        out.push_back(mods[i].modifier);
      }
    }
  }
  drmModeFreePropertyBlob(blob);
  return out;
}

}  // namespace

bool DrmBackend::InitGbm() {
  // DriverProbe returns 0 when the primary plane advertises none of the
  // formats we know how to drive; surface that clearly instead of letting
  // gbm_surface_create fail with a generic nullptr.
  if (resolved_->primary_format == 0) {
    ihs::log::error(
        "[DrmBackend] primary plane advertises no supported format "
        "(XRGB8888/XBGR8888/ARGB8888/ABGR8888/RGB565). Override with "
        "--drm-primary-format if you know what's there.");
    return false;
  }

  gbm_device_ = gbm_create_device(drm_dev_->fd());
  if (!gbm_device_) {
    ihs::log::error("[DrmBackend] gbm_create_device failed");
    return false;
  }

  return CreateGbmSurface();
}

// The GBM surface alone, at the current fb_w_/fb_h_. Split from InitGbm so an
// extent change re-runs the allocation bring-up ran, including the
// modifier-aware attempt and its fallback -- the modifier set is a property of
// the plane, not of the extent, so re-querying it is the correct thing to do.
bool DrmBackend::CreateGbmSurface() {
  // Try gbm_surface_create_with_modifiers first when the kernel
  // advertises any modifiers for our format. NVIDIA L4T's GBM only
  // implements the modifier-aware entrypoint (legacy gbm_surface_create
  // returns ENOSYS); modifier-aware also gives us the right plumbing
  // on newer Mesa drivers that require non-LINEAR tilings for scanout.
  if (resolved_->primary_plane != 0) {
    const auto modifiers = QueryPlaneModifiers(
        drm_dev_->fd(), resolved_->primary_plane, resolved_->primary_format);
    if (!modifiers.empty()) {
      gbm_surface_ = gbm_surface_create_with_modifiers(
          gbm_device_, fb_w_, fb_h_, resolved_->primary_format,
          modifiers.data(), static_cast<unsigned>(modifiers.size()));
      if (gbm_surface_) {
        ihs::log::info(
            "[DrmBackend] gbm_surface_create_with_modifiers OK "
            "(format={}, {} IN_FORMATS modifiers)",
            drm::format_name(resolved_->primary_format), modifiers.size());
        return true;
      }
      ihs::log::debug(
          "[DrmBackend] gbm_surface_create_with_modifiers failed "
          "(errno={}); falling back to legacy gbm_surface_create",
          errno);
    }
  }

  gbm_surface_ =
      gbm_surface_create(gbm_device_, fb_w_, fb_h_, resolved_->primary_format,
                         GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
  if (!gbm_surface_) {
    ihs::log::error("[DrmBackend] gbm_surface_create(format={}) failed",
                    drm::format_name(resolved_->primary_format));
    return false;
  }
  ihs::log::info("[DrmBackend] gbm_surface_create OK (format={}, legacy path)",
                 drm::format_name(resolved_->primary_format));
  return true;
}

bool DrmBackend::InitEgl() {
  const auto get_platform_display =
      reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
          eglGetProcAddress("eglGetPlatformDisplayEXT"));
  if (get_platform_display) {
    egl_display_ =
        get_platform_display(EGL_PLATFORM_GBM_KHR, gbm_device_, nullptr);
  } else {
    egl_display_ =
        eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(gbm_device_));
  }
  if (egl_display_ == EGL_NO_DISPLAY) {
    ihs::log::error("[DrmBackend] eglGetPlatformDisplay failed");
    return false;
  }

  EGLint major = 0;
  EGLint minor = 0;
  if (!eglInitialize(egl_display_, &major, &minor)) {
    ihs::log::error("[DrmBackend] eglInitialize failed: 0x{:x}", eglGetError());
    return false;
  }
  IHS_DEBUG("[DrmBackend] EGL {}.{}", major, minor);

  if (!eglBindAPI(EGL_OPENGL_ES_API)) {
    ihs::log::error("[DrmBackend] eglBindAPI failed");
    return false;
  }

  // eglChooseConfig returns any config whose bit-sizes cover the request —
  // it does not constrain EGL_NATIVE_VISUAL_ID, so the first hit often has
  // a visual that doesn't match the GBM surface and eglCreateWindowSurface
  // fails with EGL_BAD_MATCH. List all candidates and pick one whose
  // native visual matches the GBM format we used for the surface.
  const EGLint* egl_attrs = EglAttrsFor(resolved_->primary_format);
  EGLint num_configs = 0;
  if (!eglChooseConfig(egl_display_, egl_attrs, nullptr, 0, &num_configs) ||
      num_configs < 1) {
    ihs::log::error("[DrmBackend] eglChooseConfig (count) failed: 0x{:x}",
                    eglGetError());
    return false;
  }
  std::vector<EGLConfig> configs(static_cast<size_t>(num_configs));
  if (!eglChooseConfig(egl_display_, egl_attrs, configs.data(), num_configs,
                       &num_configs)) {
    ihs::log::error("[DrmBackend] eglChooseConfig (fill) failed: 0x{:x}",
                    eglGetError());
    return false;
  }

  auto attr = [this](EGLConfig c, EGLint id) -> EGLint {
    EGLint v = 0;
    eglGetConfigAttrib(egl_display_, c, id, &v);
    return v;
  };

  if (cfg_.debug_backend) {
    ihs::log::info("[DrmBackend] {} candidate EGL configs", num_configs);
    for (EGLint i = 0; i < num_configs; ++i) {
      EGLConfig c = configs[static_cast<size_t>(i)];
      ihs::log::info(
          "[DrmBackend]   [{}] visual=0x{:08x} R{}G{}B{}A{} depth={} "
          "stencil={} samples={} caveat=0x{:x} renderable=0x{:x} "
          "surface=0x{:x} conformant=0x{:x}",
          i, static_cast<unsigned>(attr(c, EGL_NATIVE_VISUAL_ID)),
          attr(c, EGL_RED_SIZE), attr(c, EGL_GREEN_SIZE),
          attr(c, EGL_BLUE_SIZE), attr(c, EGL_ALPHA_SIZE),
          attr(c, EGL_DEPTH_SIZE), attr(c, EGL_STENCIL_SIZE),
          attr(c, EGL_SAMPLES),
          static_cast<unsigned>(attr(c, EGL_CONFIG_CAVEAT)),
          static_cast<unsigned>(attr(c, EGL_RENDERABLE_TYPE)),
          static_cast<unsigned>(attr(c, EGL_SURFACE_TYPE)),
          static_cast<unsigned>(attr(c, EGL_CONFORMANT)));
    }
  }

  // Pick the best config among those whose native visual matches the GBM
  // surface format. The "best" depends on what the main window surface is
  // actually used for:
  //
  //   Compositor ON (BUILD_COMPOSITOR=1)
  //     Flutter renders every layer into an EglFboBackingStore that owns
  //     its own depth+stencil; the main surface only composites textured
  //     quads into FBO 0. It does not depth-test or stencil, so we prefer
  //     the thinnest window surface: stencil=0, the smallest depth.
  //
  //   Compositor OFF
  //     Flutter renders directly into the default framebuffer and needs
  //     stencil for clip-path operations. Prefer stencil=8 on the main
  //     surface.
  //
  // MSAA is never desirable for scanout (the kernel only reads single-
  // sample pixels, so any MSAA work is resolved and thrown away), and
  // caveat=EGL_NONE is always preferred over slow/non-conformant flags.
#if BUILD_COMPOSITOR
  constexpr EGLint kPreferredStencil = 0;
#else
  constexpr EGLint kPreferredStencil = 8;
#endif
  const EGLint preferred_alpha = PreferredAlphaFor(resolved_->primary_format);

  auto abs_diff = [](const EGLint a, const EGLint b) -> EGLint {
    return a > b ? a - b : b - a;
  };

  // Lower tuple = better. std::tuple's lexicographic operator< gives us
  // strict priority ordering without nested branches.
  using Score = std::tuple<EGLint, EGLint, EGLint, EGLint, EGLint>;
  auto score = [&](const EGLint i) -> Score {
    EGLConfig c = configs[static_cast<size_t>(i)];
    return {
        attr(c, EGL_SAMPLES),                                    // 1
        attr(c, EGL_CONFIG_CAVEAT) == EGL_NONE ? 0 : 1,          // 2
        abs_diff(attr(c, EGL_ALPHA_SIZE), preferred_alpha),      // 3
        abs_diff(attr(c, EGL_STENCIL_SIZE), kPreferredStencil),  // 4
        attr(c, EGL_DEPTH_SIZE),                                 // 5
    };
  };

  egl_config_ = nullptr;
  EGLint best_idx = -1;
  for (EGLint i = 0; i < num_configs; ++i) {
    if (attr(configs[static_cast<size_t>(i)], EGL_NATIVE_VISUAL_ID) !=
        static_cast<EGLint>(resolved_->primary_format)) {
      continue;
    }
    if (best_idx < 0 || score(i) < score(best_idx)) {
      best_idx = i;
    }
  }
  if (best_idx < 0) {
    ihs::log::error(
        "[DrmBackend] no EGL config matches GBM format 0x{:x} (checked {} "
        "configs)",
        resolved_->primary_format, num_configs);
    return false;
  }
  egl_config_ = configs[static_cast<size_t>(best_idx)];
  if (cfg_.debug_backend) {
    ihs::log::info("[DrmBackend] selected config [{}] (compositor={})",
                   best_idx, BUILD_COMPOSITOR ? "on" : "off");
  }

  egl_context_ = eglCreateContext(egl_display_, egl_config_, EGL_NO_CONTEXT,
                                  kEsContextAttribs.data());
  if (egl_context_ == EGL_NO_CONTEXT) {
    ihs::log::error("[DrmBackend] eglCreateContext failed: 0x{:x}",
                    eglGetError());
    return false;
  }
  egl_resource_context_ = eglCreateContext(
      egl_display_, egl_config_, egl_context_, kEsContextAttribs.data());
  egl_texture_context_ = eglCreateContext(
      egl_display_, egl_config_, egl_context_, kEsContextAttribs.data());

#if BUILD_COMPOSITOR
  // The plane compositor draws into buffers of its own, and a driver may
  // allocate the window's as soon as it is current.
  const char* extensions = eglQueryString(egl_display_, EGL_EXTENSIONS);
  window_unused_ =
      resolved_->use_plane_compositor && extensions != nullptr &&
      std::strstr(extensions, "EGL_KHR_surfaceless_context") != nullptr;
#endif

  return CreateEglWindowSurface();
}

// The EGL window surface over gbm_surface_. Split from InitEgl so an extent
// change can re-create it against a fresh GBM surface without rebuilding the
// display, the config or the three contexts, none of which depend on the
// extent.
bool DrmBackend::CreateEglWindowSurface() {
  egl_surface_ = eglCreateWindowSurface(
      egl_display_, egl_config_,
      reinterpret_cast<EGLNativeWindowType>(gbm_surface_), nullptr);
  if (egl_surface_ == EGL_NO_SURFACE) {
    ihs::log::error("[DrmBackend] eglCreateWindowSurface failed: 0x{:x}",
                    eglGetError());
    return false;
  }
  return true;
}

namespace {

// A framebuffer made for one of the gbm_surface's buffers, removed when gbm
// destroys the buffer.
struct BoFb {
  int fd;
  uint32_t fb_id;
};

void DestroyBoFb(gbm_bo* /*bo*/, void* data) {
  const auto* bo_fb = static_cast<BoFb*>(data);
  drmModeRmFB(bo_fb->fd, bo_fb->fb_id);
  delete bo_fb;
}

}  // namespace

uint32_t DrmBackend::FbForBo(gbm_bo* bo) const {
  if (const auto* bo_fb = static_cast<BoFb*>(gbm_bo_get_user_data(bo))) {
    return bo_fb->fb_id;
  }
  const uint32_t fb_id = AddFb(bo);
  if (fb_id != 0) {
    gbm_bo_set_user_data(bo, new BoFb{drm_dev_->fd(), fb_id}, DestroyBoFb);
    ++framebuffers_made_;
  }
  return fb_id;
}

uint32_t DrmBackend::AddFb(gbm_bo* bo) const {
  const uint32_t width = gbm_bo_get_width(bo);
  const uint32_t height = gbm_bo_get_height(bo);
  const uint32_t format = gbm_bo_get_format(bo);
  const uint64_t modifier = gbm_bo_get_modifier(bo);
  const int plane_count = gbm_bo_get_plane_count(bo);

  // The gbm_surface is created with_modifiers, so on tiled/compressed
  // allocators (e.g. the Mali blob's AFBC on rk3588) the front buffer
  // carries a non-linear modifier. The legacy drmModeAddFB is
  // modifier-blind and tells KMS the buffer is linear — the display
  // controller then scans tiled data as linear and underflows
  // (rockchip VOP2 POST_BUF_EMPTY → green/black field). Propagate the
  // real modifier via drmModeAddFB2WithModifiers, mirroring
  // DrmCompositor::ImportBoAsFb.
  uint32_t handles[4] = {};
  uint32_t pitches[4] = {};
  uint32_t offsets[4] = {};
  uint64_t modifiers[4] = {};
  for (int i = 0; i < plane_count && i < 4; ++i) {
    handles[i] = gbm_bo_get_handle_for_plane(bo, i).u32;
    pitches[i] = gbm_bo_get_stride_for_plane(bo, i);
    offsets[i] = gbm_bo_get_offset(bo, i);
    modifiers[i] = modifier;
  }

  uint32_t fb_id = 0;
  const bool use_modifiers = (modifier != DRM_FORMAT_MOD_INVALID) &&
                             (modifier != DRM_FORMAT_MOD_LINEAR);
  if (use_modifiers) {
    if (drmModeAddFB2WithModifiers(drm_dev_->fd(), width, height, format,
                                   handles, pitches, offsets, modifiers, &fb_id,
                                   DRM_MODE_FB_MODIFIERS) != 0) {
      ihs::log::error(
          "[DrmBackend] drmModeAddFB2WithModifiers({}x{}, fmt=0x{:08x}, "
          "mod=0x{:016x}, planes={}): {}",
          width, height, format, modifier, plane_count, std::strerror(errno));
      return 0;
    }
  } else if (drmModeAddFB2(drm_dev_->fd(), width, height, format, handles,
                           pitches, offsets, &fb_id, 0) != 0) {
    ihs::log::error(
        "[DrmBackend] drmModeAddFB2({}x{}, fmt=0x{:08x}, linear): {}", width,
        height, format, std::strerror(errno));
    return 0;
  }
  if (!scanout_modifier_logged_.exchange(true)) {
    ihs::log::info(
        "[DrmBackend] scanout buffer: fmt={} mod=0x{:016x} ({}), {} plane(s)",
        drm::format_name(format), modifier,
        modifier == DRM_FORMAT_MOD_INVALID  ? "invalid"
        : modifier == DRM_FORMAT_MOD_LINEAR ? "linear"
                                            : "tiled or compressed",
        plane_count);
  }
  if (cfg_.debug_backend) {
    ihs::log::debug(
        "[DrmBackend] AddFb fb_id={} {}x{} fmt=0x{:08x} mod=0x{:016x} "
        "planes={} ({})",
        fb_id, width, height, format, modifier, plane_count,
        use_modifiers ? "modifier-aware" : "linear");
  }
  return fb_id;
}

bool DrmBackend::SetInitialMode() {
  if (!current_bo_ || current_fb_ == 0) {
    return false;
  }
  // Legacy drmModeSetCrtc scans the FB at (0,0) on the CRTC and requires
  // FB dims ≥ mode dims. Framed mode (FB smaller than mode) can't be
  // centered on this path without a scratch mode-sized FB + per-frame
  // memcpy — rejected in favor of failing loudly so the user sees the
  // plane-compositor regression that pushed us here.
  if (fb_w_ != mode_.hdisplay || fb_h_ != mode_.vdisplay) {
    ihs::log::error(
        "[DrmBackend] legacy modeset reached with framed FB ({}x{} on "
        "{}x{} mode); atomic plane-compositor must succeed for framing. "
        "Remove view.width/view.height from config to run full-screen.",
        fb_w_, fb_h_, mode_.hdisplay, mode_.vdisplay);
    return false;
  }
  if (drmModeSetCrtc(drm_dev_->fd(), crtc_id_, current_fb_, 0, 0,
                     &connector_id_, 1, &mode_) != 0) {
    ihs::log::error("[DrmBackend] drmModeSetCrtc: {}", std::strerror(errno));
    return false;
  }
  mode_set_ = true;
  return true;
}

bool DrmBackend::MakeCurrent() const {
  EGLSurface surface = window_unused_ ? EGL_NO_SURFACE : egl_surface_;
  return eglMakeCurrent(egl_display_, surface, surface, egl_context_) ==
         EGL_TRUE;
}

bool DrmBackend::UseWindowSurface() {
  if (eglGetCurrentSurface(EGL_DRAW) == egl_surface_ &&
      eglGetCurrentContext() == egl_context_) {
    return true;
  }
  const bool first = std::exchange(window_unused_, false);
  if (!MakeCurrent()) {
    ihs::log::error("[DrmBackend] window surface: eglMakeCurrent: 0x{:x}",
                    eglGetError());
    return false;
  }
  if (first) {
    ihs::log::debug("[DrmBackend] window surface in use");
    // A context first made current without a surface draws to and reads from
    // nothing on framebuffer 0 (ES 3.0, 4.2.1). ES 2 has no such state.
    const auto* version =
        reinterpret_cast<const char*>(glGetString(GL_VERSION));
    const auto draw = reinterpret_cast<PFNGLDRAWBUFFERSEXTPROC>(
        eglGetProcAddress("glDrawBuffers"));
    const auto read = reinterpret_cast<PFNGLREADBUFFERNVPROC>(
        eglGetProcAddress("glReadBuffer"));
    if (version != nullptr && draw != nullptr && read != nullptr &&
        std::strncmp(version, "OpenGL ES 2", 11) != 0) {
      constexpr GLenum kBack = GL_BACK;
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      draw(1, &kBack);
      read(kBack);
    }
  }
  return true;
}

bool DrmBackend::ClearCurrent() const {
  return eglMakeCurrent(egl_display_, EGL_NO_SURFACE, EGL_NO_SURFACE,
                        EGL_NO_CONTEXT) == EGL_TRUE;
}

bool DrmBackend::MakeResourceCurrent() const {
  return eglMakeCurrent(egl_display_, EGL_NO_SURFACE, EGL_NO_SURFACE,
                        egl_resource_context_) == EGL_TRUE;
}

bool DrmBackend::TextureMakeCurrent() {
  return eglMakeCurrent(egl_display_, EGL_NO_SURFACE, EGL_NO_SURFACE,
                        egl_texture_context_) == EGL_TRUE;
}

bool DrmBackend::TextureClearCurrent() {
  return eglMakeCurrent(egl_display_, EGL_NO_SURFACE, EGL_NO_SURFACE,
                        EGL_NO_CONTEXT) == EGL_TRUE;
}

void DrmBackend::RecordFlipComplete() {
  stall_->NoteFlip();
  // Scanout-cadence profiling now lives in vsync_ (recorded per page flip via
  // DeliverVsync under IVI_VSYNC_PROFILE). This is just the debug_backend
  // per-second FPS line.
  if (!cfg_.debug_backend) {
    return;
  }
  const uint64_t now = LibFlutterEngine->GetCurrentTime();

  if (flip_submit_ns_ != 0) {
    [[maybe_unused]] const double latency_ms =
        static_cast<double>(now - flip_submit_ns_) / 1e6;
    IHS_DEBUG("[DrmBackend] flip latency: {:.2f} ms", latency_ms);
    flip_submit_ns_ = 0;
  }

  ++frame_count_;
  if (fps_epoch_ns_ == 0) {
    fps_epoch_ns_ = now;
  }
  if (const double elapsed_s = static_cast<double>(now - fps_epoch_ns_) / 1e9;
      elapsed_s >= 1.0) {
    ihs::log::info("[DrmBackend] FPS: {:.1f} ({} frames / {:.2f}s)",
                   frame_count_ / elapsed_s, frame_count_, elapsed_s);
    frame_count_ = 0;
    fps_epoch_ns_ = now;
  }
}

VsyncCallback DrmBackend::GetVsyncCallback() const {
  // IVI_DRM_VSYNC=0 disables vsync_callback wiring and lets Flutter's
  // wall-clock scheduler drive pacing. Useful for bisecting pacing
  // regressions or running on hardware where PAGE_FLIP_EVENT delivery
  // is unreliable. Anything else (unset, "1", arbitrary string) leaves
  // vsync_callback enabled.
  static const bool enabled = []() {
    const char* env = std::getenv("IVI_DRM_VSYNC");
    return !(env != nullptr && std::string_view(env) == "0");
  }();
  return enabled ? &VsyncTrampoline : nullptr;
}

void DrmBackend::VsyncTrampoline(void* user_data, const intptr_t baton) {
  // user_data is the FlutterDesktopEngineState* passed as userdata to
  // FlutterEngineInitialize. Recover the engine + backend from it; if
  // either is gone (shutdown race) drop the baton — leaking is the
  // documented price of an unresponded baton but the only safe option.
  auto* state = static_cast<FlutterDesktopEngineState*>(user_data);
  if (state == nullptr || state->view_controller == nullptr ||
      state->view_controller->engine == nullptr) {
    return;
  }
  auto* engine_obj = state->view_controller->engine;
  auto* backend = dynamic_cast<DrmBackend*>(engine_obj->GetBackend());
  if (backend == nullptr) {
    return;
  }
  backend->SetVsyncBaton(engine_obj->GetFlutterEngine(), baton);
}

bool DrmBackend::DrmVsyncProvider::IsSourcePending() const {
  // Mirror the pre-fold flip-in-flight test: the legacy page-flip latch,
  // unless an active compositor owns scanout — then its commit latch is
  // authoritative (a backing-store fallback frame still flips through the
  // legacy path, but planes_active() gates which latch to trust).
  bool flip = backend_->flip_pending_.load(std::memory_order_acquire);
#if BUILD_COMPOSITOR
  if (backend_->compositor_ && backend_->compositor_->planes_active()) {
    // A frame committed with a fence is in flight while the GPU still draws
    // it.  Waiting for its flip would start the next frame only once this one
    // is shown, the two never overlapping: the next vblank answers instead.
    flip = backend_->compositor_->IsFlipPending() &&
           !backend_->compositor_->SceneFencePending() &&
           !backend_->compositor_->FrameQueued();
  }
#endif
  return flip;
}

bool DrmBackend::DrmVsyncProvider::StartsOverLatePresent() const {
#if BUILD_COMPOSITOR
  // The GPU was done with it just too late for this vblank.  A frame it is
  // still drawing does not count as pending in the first place.
  return backend_->compositor_ && backend_->compositor_->planes_active() &&
         backend_->compositor_->FencedFlipPending();
#else
  return false;
#endif
}

uint32_t DrmBackend::DrmVsyncProvider::PeriodNs() const {
  // frame_target_time, so this is the budget Flutter is told it has. From the
  // timings for the same reason the reported rate is (#762); the two must
  // agree, which is the invariant #758 built. 60Hz when the mode says nothing,
  // since a zero budget is worse than a wrong one.
  const uint32_t exact = backend_->RefreshPeriodNs();
  return exact > 0 ? exact : 16666667U;
}

void DrmBackend::SetVsyncBaton(FLUTTER_API_SYMBOL(FlutterEngine) engine,
                               const intptr_t baton) {
  // Cache the engine handle for OnSessionResumed (which needs it to
  // ScheduleFrame), then hand the baton to the provider. SubmitBaton stores
  // it, and — via our IsSourcePending() override — either waits for the
  // in-flight page flip to return it or drains it inline for an idle pipeline
  // (first frame / post-resume / waking on input), leaving it parked if the
  // runner isn't wired yet so the #210 kick latch delivers it (SetEngine).
  engine_handle_.store(engine, std::memory_order_release);
  vsync_.SubmitBaton(engine, baton);
}

std::pair<uint32_t, uint32_t> DrmBackend::FbExtentForMode(
    const std::optional<uint32_t> requested_w,
    const std::optional<uint32_t> requested_h,
    const drmModeModeInfo& mode) {
  return {
      std::min<uint32_t>(requested_w.value_or(mode.hdisplay), mode.hdisplay),
      std::min<uint32_t>(requested_h.value_or(mode.vdisplay), mode.vdisplay)};
}

DrmBackend::Extents DrmBackend::ExtentsForMode(
    const std::optional<uint32_t> requested_w,
    const std::optional<uint32_t> requested_h,
    const int rotation,
    const drmModeModeInfo& mode) {
  Extents e;
  if (rotation == 0) {
    std::tie(e.fb_w, e.fb_h) = FbExtentForMode(requested_w, requested_h, mode);
    e.render_w = e.fb_w;
    e.render_h = e.fb_h;
    return e;
  }
  e.fb_w = mode.hdisplay;
  e.fb_h = mode.vdisplay;
  const bool swap = rotation == 90 || rotation == 270;
  const uint32_t turned_w = swap ? mode.vdisplay : mode.hdisplay;
  const uint32_t turned_h = swap ? mode.hdisplay : mode.vdisplay;
  e.render_w = std::min<uint32_t>(requested_w.value_or(turned_w), turned_w);
  e.render_h = std::min<uint32_t>(requested_h.value_or(turned_h), turned_h);
  return e;
}

DrmBackend::ModeChange DrmBackend::ClassifyModeChange(
    const drmModeModeInfo& picked,
    const drmModeModeInfo& current) {
  if (picked.hdisplay != current.hdisplay ||
      picked.vdisplay != current.vdisplay) {
    return ModeChange::kExtent;
  }
  const bool same_timing =
      picked.clock == current.clock && picked.htotal == current.htotal &&
      picked.vtotal == current.vtotal && picked.flags == current.flags;
  return same_timing ? ModeChange::kNone : ModeChange::kRefreshOnly;
}

bool DrmBackend::OnOutputReconfigured() {
  if (drm_dev_ == nullptr || connector_id_ == 0) {
    return false;
  }
  drmModeConnector* connector =
      drmModeGetConnector(drm_dev_->fd(), connector_id_);
  if (connector == nullptr) {
    ihs::log::warn(
        "[DrmBackend] reconfigure: connector {} is gone; keeping the current "
        "mode",
        connector_id_);
    return false;
  }
  const std::string label = "id " + std::to_string(connector_id_);
  const std::optional<drmModeModeInfo> picked = SelectMode(connector, label);
  // A different display on the same connector can bring a different physical
  // size with the same mode; PhysicalSize() has to follow it.
  const bool size_changed = connector->mmWidth != connector_mm_width_ ||
                            connector->mmHeight != connector_mm_height_;
  connector_mm_width_ = connector->mmWidth;
  connector_mm_height_ = connector->mmHeight;
  drmModeFreeConnector(connector);

  if (!picked.has_value()) {
    // SelectMode has already said why. A startup failure is fatal; here it
    // only means we keep driving what we have, which still works.
    ihs::log::warn(
        "[DrmBackend] reconfigure: no usable mode on connector {}; keeping "
        "{}x{}@{}Hz",
        connector_id_, mode_.hdisplay, mode_.vdisplay, mode_.vrefresh);
    return size_changed;
  }
  return RequestModeChange(*picked) != ModeChange::kNone || size_changed;
}

DrmBackend::ModeChange DrmBackend::RequestModeChange(
    const drmModeModeInfo& mode) {
  const ModeChange change = ClassifyModeChange(mode, mode_);
  if (change != ModeChange::kExtent) {
    // A queued extent change is for a mode the connector no longer asks for.
    // Left in place, the next present would adopt it on a panel that has gone
    // back to the mode being driven (#985).
    std::optional<drmModeModeInfo> dropped;
    {
      const std::lock_guard<std::mutex> lock(pending_extent_mu_);
      dropped = pending_extent_mode_;
      pending_extent_mode_.reset();
      // A new render size the app asked for still stands.
      extent_change_pending_.store(size_change_pending_,
                                   std::memory_order_release);
    }
    if (dropped.has_value()) {
      ihs::log::info(
          "[DrmBackend] mode change to {}x{}@{}Hz dropped; {}x{}@{}Hz "
          "requested",
          dropped->hdisplay, dropped->vdisplay, dropped->vrefresh,
          mode.hdisplay, mode.vdisplay, mode.vrefresh);
      if (change == ModeChange::kNone) {
        return ModeChange::kExtentCancelled;
      }
    }
  }
  if (change == ModeChange::kNone) {
    return change;  // already driving it
  }

  if (change == ModeChange::kExtent) {
    // Latch only. Adopting an extent means destroying the GBM surface
    // eglSwapBuffers draws into and the EGL window surface over it, which is
    // the raster thread's to do -- see ApplyPendingExtentChange, which the
    // next present runs. Nothing here touches mode_, fb_w_/fb_h_ or the flip
    // state: the raster thread owns all of it from the moment the latch is
    // published, so there is no window where a commit sees half a change.
    ihs::log::info(
        "[DrmBackend] mode change to {}x{}@{}Hz requested, driving {}x{}@{}Hz; "
        "rebuilding scanout on the next present",
        mode.hdisplay, mode.vdisplay, mode.vrefresh, mode_.hdisplay,
        mode_.vdisplay, mode_.vrefresh);
    {
      const std::lock_guard<std::mutex> lock(pending_extent_mu_);
      pending_extent_mode_ = mode;
    }
    extent_change_pending_.store(true, std::memory_order_release);
    KickFrameForModeChange();
    return change;
  }

  // Refresh-only change, adopted here. Quiesce exactly as a session pause
  // does: no PAGE_FLIP_EVENT is coming for a commit made against the old mode,
  // and the queued-frame handler that would commit it never runs.
  ihs::log::info(
      "[DrmBackend] {}x{} timing changed, {}Hz -> {}Hz; re-modesetting on the "
      "next present",
      mode_.hdisplay, mode_.vdisplay, mode_.vrefresh, mode.vrefresh);
  flip_pending_.store(false, std::memory_order_release);
  DropQueuedFlip();
  if (drm_display_ != nullptr) {
    drm_display_->WakeFlipDrain();
  }

  mode_ = mode;
  // The next Present re-modesets, rather than committing a new mode under a
  // flip that may still be in flight. Same mechanism OnSessionResumed uses.
  mode_set_ = false;

#if BUILD_COMPOSITOR
  if (compositor_ != nullptr &&
      !compositor_->OnModeChanged(mode_, fb_w_, fb_h_, render_w_, render_h_)) {
    ihs::log::error(
        "[DrmBackend] reconfigure: compositor rebind failed; the plane path "
        "will keep committing the old timing");
  }
#endif

  KickFrameForModeChange();
  return change;
}

// Neither branch of RequestModeChange produces a frame, and an idle UI will not
// ask for one -- but both need a present to run before they reach the panel.
// Same two cases as resume: drain a parked baton, else prompt the engine.
void DrmBackend::KickFrameForModeChange() {
  if (auto* engine = engine_handle_.load(std::memory_order_acquire)) {
    if (!vsync_.DeliverParkedBaton()) {
      ScheduleFrameOnPlatform(engine);
    }
  }
}

bool DrmBackend::RequestRenderSize(const std::optional<uint32_t> width,
                                   const std::optional<uint32_t> height) {
#if !BUILD_COMPOSITOR
  if (cfg_.rotation != 0) {
    return false;
  }
#endif
  {
    const std::lock_guard<std::mutex> lock(pending_extent_mu_);
    size_w_ = width.has_value() ? width : cfg_.width;
    size_h_ = height.has_value() ? height : cfg_.height;
    size_change_pending_ = true;
  }
  if (width.has_value() && height.has_value()) {
    ihs::log::info("[DrmBackend] render size {}x{} requested", *width, *height);
  } else {
    ihs::log::info("[DrmBackend] render size handed back to the config");
  }
  extent_change_pending_.store(true, std::memory_order_release);
  KickFrameForModeChange();
  return true;
}

void DrmBackend::SetExtentAdoptedHandler(std::function<void()> handler) {
  const std::lock_guard<std::mutex> lock(pending_extent_mu_);
  extent_adopted_ = std::move(handler);
}

void DrmBackend::NotifyExtentAdopted() {
  std::function<void()> handler;
  {
    const std::lock_guard<std::mutex> lock(pending_extent_mu_);
    handler = extent_adopted_;
  }
  auto* runner = platform_task_runner_.load(std::memory_order_acquire);
  if (!handler || runner == nullptr || runner->GetStrandContext() == nullptr) {
    return;
  }
  asio::post(*runner->GetStrandContext(),
             [handler = std::move(handler)]() { handler(); });
}

// Drop the scanout surfaces and everything naming their buffers. The order
// mirrors the destructor's, which is the one this backend is proven on:
// unbind so the driver stops holding the surface, drop the EGL surface, then
// the KMS FBs and the buffers they named, then the GBM surface those buffers
// came out of. A buffer still bound to the CRTC survives the RmFB -- the
// kernel holds its own reference until the next modeset replaces it, which is
// what the caller arms mode_set_ = false for.
//
// Raster thread only, and only with the flip path quiesced.
void DrmBackend::DestroyScanoutSurfaces() {
  if (egl_display_ != EGL_NO_DISPLAY) {
    eglMakeCurrent(egl_display_, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);
    if (egl_surface_ != EGL_NO_SURFACE) {
      eglDestroySurface(egl_display_, egl_surface_);
      egl_surface_ = EGL_NO_SURFACE;
    }
  }
  pending_fb_ = 0;
  if (pending_bo_ != nullptr) {
    gbm_surface_release_buffer(gbm_surface_, pending_bo_);
    pending_bo_ = nullptr;
  }
  current_fb_ = 0;
  if (current_bo_ != nullptr) {
    gbm_surface_release_buffer(gbm_surface_, current_bo_);
    current_bo_ = nullptr;
  }
  if (gbm_surface_ != nullptr) {
    gbm_surface_destroy(gbm_surface_);
    gbm_surface_ = nullptr;
  }
}

// Bind the fresh surfaces, re-arm the modeset, and hand the compositor the
// configuration it is now expected to commit. Both outcomes of a rebuild run
// this -- the new extent and a revert to the old one -- because either way the
// surfaces are new objects the CRTC has never been pointed at.
//
// A failed bind is reported rather than returned: the engine re-binds through
// make_current before the next frame anyway, and what it costs here is the
// compositor's GL reallocation, which says so itself.
void DrmBackend::FinishScanoutRebuild() {
  if (!MakeCurrent()) {
    ihs::log::error(
        "[DrmBackend] scanout rebuild: MakeCurrent failed; the compositor's "
        "reallocation below will fail with it");
  }
  // Set before the compositor is told, so a plane-path commit on this same
  // pass carries ALLOW_MODESET too.
  mode_set_ = false;
#if BUILD_COMPOSITOR
  if (compositor_ != nullptr &&
      !compositor_->OnModeChanged(mode_, fb_w_, fb_h_, render_w_, render_h_)) {
    ihs::log::error(
        "[DrmBackend] scanout rebuild: compositor rebuild failed; the plane "
        "path is no longer usable at this mode");
  }
#endif
}

bool DrmBackend::ApplyPendingExtentChange() {
  if (!extent_change_pending_.load(std::memory_order_acquire)) {
    return false;
  }
  drmModeModeInfo picked{};
  std::optional<uint32_t> size_w;
  std::optional<uint32_t> size_h;
  {
    const std::lock_guard<std::mutex> lock(pending_extent_mu_);
    if (!pending_extent_mode_.has_value() && !size_change_pending_) {
      extent_change_pending_.store(false, std::memory_order_release);
      return false;
    }
    // A new render size alone keeps the mode.
    picked = pending_extent_mode_.value_or(mode_);
    pending_extent_mode_.reset();
    size_change_pending_ = false;
    size_w = size_w_;
    size_h = size_h_;
  }
  extent_change_pending_.store(false, std::memory_order_release);

  // Same rule InitDrm picks the FB size by, so a requested (framed) size
  // survives the change and an unrequested one follows the panel.
  const Extents next = ExtentsForMode(size_w, size_h, cfg_.rotation, picked);
  const uint32_t new_w = next.fb_w;
  const uint32_t new_h = next.fb_h;

  // Quiesce on this thread rather than from the latch. WaitForPendingFlip
  // returns once the completion handler has run, so nothing on the platform
  // strand is left mid-update of current_bo_/pending_bo_ when the teardown
  // below walks them -- which clearing flip_pending_ from the other side would
  // not give us. The two gates above this call in the present hook cover the
  // cases where a flip never completes at all.
  (void)WaitForPendingFlip();
  DropQueuedFlip();

  const drmModeModeInfo prev_mode = mode_;
  const uint32_t prev_w = fb_w_;
  const uint32_t prev_h = fb_h_;
  const uint32_t prev_render_w = render_w_;
  const uint32_t prev_render_h = render_h_;

  DestroyScanoutSurfaces();
  mode_ = picked;
  fb_w_ = new_w;
  fb_h_ = new_h;
  render_w_ = next.render_w;
  render_h_ = next.render_h;

  if (!CreateGbmSurface() || !CreateEglWindowSurface()) {
    // The old surfaces are already gone, so there is nothing to keep driving
    // with -- go back to the extent that was working rather than leave the
    // rasterizer with no surface to swap.
    ihs::log::error(
        "[DrmBackend] extent change to {}x{} failed to allocate; reverting to "
        "{}x{}",
        new_w, new_h, prev_w, prev_h);
    DestroyScanoutSurfaces();
    mode_ = prev_mode;
    fb_w_ = prev_w;
    fb_h_ = prev_h;
    render_w_ = prev_render_w;
    render_h_ = prev_render_h;
    if (!CreateGbmSurface() || !CreateEglWindowSurface()) {
      ihs::log::critical(
          "[DrmBackend] scanout surfaces are gone and will not reallocate at "
          "either extent; presents cannot continue");
      return false;
    }
    // Back on what was working, but on new surface objects, so the next commit
    // still has to be a modeset.
    FinishScanoutRebuild();
    // The view recorded a pixel ratio for the extent that failed. The handler
    // resolves it again against the mode we are back on, and re-sends the
    // window metrics and the display metadata with it.
    NotifyExtentAdopted();
    KickFrameForModeChange();
    return false;  // from the engine's side, nothing changed
  }
  FinishScanoutRebuild();

  ihs::log::info(
      "[DrmBackend] extent change applied: mode {}x{}@{}Hz, fb {}x{} (was "
      "{}x{} fb {}x{})",
      mode_.hdisplay, mode_.vdisplay, mode_.vrefresh, fb_w_, fb_h_,
      prev_mode.hdisplay, prev_mode.vdisplay, prev_w, prev_h);

  // The engine's viewport is still sized to the old extent, and the metadata
  // the reconfigure re-sent described it. Both are the view's to redo, on the
  // platform thread.
  NotifyExtentAdopted();
  // The present that called this acks without swapping, so the first frame at
  // the new extent has to be asked for. The window metrics above normally
  // produce one on their own; this covers the case where they do not, which is
  // a framed config whose FB size did not move even though the mode did.
  KickFrameForModeChange();
  return true;
}

void DrmBackend::OnSessionPaused() {
  ihs::log::info("[DrmBackend] session paused (VT switch-out)");
  session_paused_.store(true, std::memory_order_release);
#if BUILD_COMPOSITOR
  if (compositor_) {
    compositor_->SetPaused(true);
  }
  // Each additional output commits on its own CRTC with the same revoked
  // master, so each is gated the same way (#856).
  const std::lock_guard<std::mutex> lock(outputs_mu_);
  for (const auto& extra : extra_outputs_) {
    extra.compositor->SetPaused(true);
  }
#endif
  // Drop the legacy-path flip latch too. PAGE_FLIP_EVENT won't come for
  // a commit submitted before the revoke; the next Present after resume
  // will start a fresh flip cycle. Same for a depth-2 queued frame: the
  // handler that would have committed it never runs.
  flip_pending_.store(false, std::memory_order_release);
  DropQueuedFlip();
  if (drm_display_ != nullptr) {
    drm_display_->WakeFlipDrain();  // nothing will arrive; unpark the waiter
  }
}

void DrmBackend::OnSessionResumed(const int new_fd) {
  // preserve-fd contract: the new fd should equal the one we took at
  // init. If it doesn't, something has changed about the underlying
  // libseat backend's behavior — log loudly because the rest of the
  // backend assumes per-fd state survived the round trip.
  if (drm_dev_ && new_fd != drm_dev_->fd()) {
    ihs::log::error(
        "[DrmBackend] resume: fd changed ({} -> {}) — preserve-fd contract "
        "violated; per-fd state (FB ids, EGL/GBM, property cache) is stale "
        "and the next commit will likely fail",
        drm_dev_->fd(), new_fd);
  }
  ihs::log::info("[DrmBackend] session resumed (VT switch-in, fd={})", new_fd);
  session_paused_.store(false, std::memory_order_release);
#if BUILD_COMPOSITOR
  if (compositor_) {
    compositor_->OnResume();
  }
  const std::lock_guard<std::mutex> lock(outputs_mu_);
  // Whoever held the card meanwhile may have reprogrammed these CRTCs too;
  // each re-modesets on its next commit. The frame scheduled below is every
  // view's.
  for (const auto& extra : extra_outputs_) {
    // Another card's resume brings its outputs back (ResumeOtherCard).
    if (extra.compositor->card() == nullptr) {
      extra.compositor->OnResume();
    }
  }
#endif
  mode_set_ = false;

  // Post-resume re-modeset is blocking with no PAGE_FLIP_EVENT (same as
  // initial startup). SetVsyncBaton's flip-in-flight check handles
  // this automatically: it sees flip_pending_=false and kicks any
  // baton inline. We just need to make sure Flutter actually asks for
  // a baton (idle UI case) below.

  auto* engine = engine_handle_.load(std::memory_order_acquire);
  if (engine == nullptr) {
    ihs::log::warn(
        "[DrmBackend] resume: no engine handle yet; redraw skipped (UI must "
        "tick on its own)");
    return;
  }

  // Two cases:
  //  - Flutter was parked on a stored baton when pause hit (vsync_callback
  //    enabled, idle UI waiting on OnVsync): drain it now so Flutter
  //    wakes and renders the re-modeset frame. PostOnVsync routes the
  //    delivery through the platform task runner.
  //  - No pending baton (wall-clock pacer, or no in-flight vsync request):
  //    ScheduleFrame to prompt Flutter into a new frame request, which
  //    our reset kick will deliver as the first-baton inline-fire.
  if (vsync_.DeliverParkedBaton()) {
    ihs::log::info("[DrmBackend] resume: drained pending baton");
  } else {
    const FlutterEngineResult r = ScheduleFrameOnPlatform(engine);
    if (r != kSuccess) {
      ihs::log::warn("[DrmBackend] resume: ScheduleFrame failed (rc={})",
                     static_cast<int>(r));
    } else {
      ihs::log::info("[DrmBackend] resume: ScheduleFrame requested (idle UI)");
    }
  }
}

void DrmBackend::DropQueuedFlip() {
  // Release a depth-2 frame that will never be committed: teardown, or a VT
  // switch-out whose flip completion never arrives. The gbm_surface only has
  // a few buffers, so one leaked here starves the swap for good.
  gbm_bo* bo = nullptr;
  {
    std::lock_guard<std::mutex> lk(queued_flip_mutex_);
    bo = queued_bo_;
    queued_bo_ = nullptr;
    queued_fb_ = 0;
  }
  if (bo == nullptr) {
    return;
  }
  gbm_surface_release_buffer(gbm_surface_, bo);
}

void DrmBackend::OnLegacyFlipComplete() {
  // The page flip just promoted pending → scanout. What was scanned out
  // before is now safe to release. Its framebuffer stays with the buffer
  // (see FbForBo): removing it here is what held #913 at 30 fps.
  if (current_bo_) {
    gbm_surface_release_buffer(gbm_surface_, current_bo_);
  }
  current_bo_ = pending_bo_;
  current_fb_ = pending_fb_;
  pending_bo_ = nullptr;
  pending_fb_ = 0;
  flip_pending_.store(false, std::memory_order_release);
  // Depth 2: a frame finished during that scanout and is waiting for the
  // CRTC. Commit it here, which is the earliest KMS will take it. Nothing is
  // queued at depth 1, so this costs one uncontended lock.
  gbm_bo* queued_bo = nullptr;
  uint32_t queued_fb = 0;
  // Armed inside the lock below, before the ioctl. This flip cannot race its
  // own event -- we are on the reader thread -- but it does race the
  // rasterizer's queue check, which reads this latch to decide between
  // queueing and flipping directly. Arm after the unlock and Present can still
  // slip through in the gap, costing an EBUSY and an unsynchronised write to
  // pending_bo_; arm under the lock and it cannot. Non-movable, hence optional.
  std::optional<ScopedFlipArm> arm;
  {
    std::lock_guard<std::mutex> lk(queued_flip_mutex_);
    queued_bo = queued_bo_;
    queued_fb = queued_fb_;
    queued_bo_ = nullptr;
    queued_fb_ = 0;
    if (queued_bo != nullptr) {
      arm.emplace(flip_pending_, vsync_, /*nonblocking=*/true,
                  /*drives_vsync=*/true, /*mirror_source_pending=*/false);
    }
  }
  if (queued_bo != nullptr) {
    if (drmModePageFlip(drm_dev_->fd(), crtc_id_, queued_fb,
                        DRM_MODE_PAGE_FLIP_EVENT,
                        static_cast<IFlipSink*>(this)) == 0) {
      pending_bo_ = queued_bo;
      pending_fb_ = queued_fb;
      pending_serial_ = queued_serial_;
      arm->Commit();
    } else {
      // The frame is unpresentable; drop it rather than leak the buffer, and
      // leave flip_pending_ clear so the next Present commits directly.
      ihs::log::warn("[DrmBackend] queued drmModePageFlip: {}",
                     std::strerror(errno));
      gbm_surface_release_buffer(gbm_surface_, queued_bo);
    }
  }
  // The reader thread may have drained this event while the rasterizer was
  // entering its poll. Wake it rather than let it wait out the budget (#367).
  if (drm_display_ != nullptr) {
    drm_display_->WakeFlipDrain();
  }
  RecordFlipComplete();
}

void DrmBackend::UnifiedPageFlipHandler(int /*fd*/,
                                        unsigned int sequence,
                                        unsigned int tv_sec,
                                        unsigned int tv_usec,
                                        void* user_data) {
  // Diagnostic: log every Nth flip to see the asio monitor cadence.
  // Set IVI_DRM_FLIP_TRACE=1 to log every flip (very chatty); unset or
  // anything else logs every 60th (≈ once per second at 60Hz).
  static const bool flip_trace = []() {
    const char* env = std::getenv("IVI_DRM_FLIP_TRACE");
    return env != nullptr && std::string_view(env) == "1";
  }();
  static std::atomic<uint64_t> flip_count{0};
  const uint64_t n = flip_count.fetch_add(1, std::memory_order_relaxed) + 1;
  // First flip at info says the reader is live; everything after is a
  // heartbeat, and once a second for the life of the process is not something
  // an operator's log should carry at info.
  // The unprompted heartbeat is a development aid: debug records are emitted
  // by default, so leaving it on in a release build costs a line a second for
  // the life of the process. IVI_DRM_FLIP_TRACE is an explicit request and
  // stays available in every build.
#ifdef NDEBUG
  constexpr bool kHeartbeat = false;
#else
  constexpr bool kHeartbeat = true;
#endif
  if (n == 1) {
    ihs::log::info("[DrmBackend] first flip handled (asio monitor)");
  } else if (flip_trace || (kHeartbeat && (n % 60) == 0)) {
    ihs::log::debug("[DrmBackend] flip #{} handled (asio monitor)", n);
  }
  // Route the completion to the exact committer: the backend for a legacy
  // Present() page flip, or a compositor for a scene/atomic commit — each
  // registered itself as the flip's IFlipSink. The sink records the flip and,
  // for the vsync-driving output, returns the baton (see DeliverVsyncFromFlip).
  // This lets one backend's flip reader serve several compositors (one per
  // output) without a CRTC id in the v2 event.
  //
  // Only to a sink that still exists: a late event for one already destroyed
  // is dropped (see FlipSinks).
  if (!FlipSinks::Dispatch(user_data, sequence, tv_sec, tv_usec)) {
    ihs::log::debug("[DrmBackend] flip event for a sink that is gone; dropped");
  }
}

void DrmBackend::DeliverVsyncFromFlip(const unsigned int tv_sec,
                                      const unsigned int tv_usec) {
  // Return the vsync baton stamped with the kernel-provided scanout time
  // (tv_sec/tv_usec from the PAGE_FLIP_EVENT) rather than the handler-dispatch
  // wall clock, so the [DrmVsync] cadence isn't inflated by asio scheduling
  // jitter (matches the software sink). Already on the platform task runner
  // thread, but DeliverVsync still marshals OnVsync onto the runner strand for
  // uniformity; the one extra task hop is harmless.
  const uint64_t tv_ns = static_cast<uint64_t>(tv_sec) * 1'000'000'000ULL +
                         static_cast<uint64_t>(tv_usec) * 1000ULL;
  // Record the scanout endpoint for motion-to-photon before returning the
  // baton. The cutoff is the frame_start of the most recent baton — the input
  // cutoff of the frame this flip presents. Marshaled onto the platform runner
  // so it shares a thread with DrmSeat's RecordInput.
  profiling::MarshalRecordPresent(
      platform_task_runner_.load(std::memory_order_acquire),
      GetMotionToPhoton(), tv_ns, vsync_.LastDeliveredFrameStartNs(), "drm");
  vsync_.DeliverVsync(tv_ns);
}

void DrmBackend::OnFlipEvent(const unsigned int sequence,
                             const unsigned int tv_sec,
                             const unsigned int tv_usec) {
  // Present() wrote the pending fields before arming the latch, with a
  // release. The kernel orders that before this event, but nothing the
  // language can see does; reading the latch first makes those writes visible
  // here.
  (void)flip_pending_.load(std::memory_order_acquire);
  // The frame this flip shows, read before the completion promotes a queued
  // one into pending.
  const uint64_t shown = pending_serial_;
  OnLegacyFlipComplete();
  // A legacy Present() is the primary compositor's GL fallback; tell it which
  // of its frames is on screen.
#if BUILD_COMPOSITOR
  if (compositor_ != nullptr) {
    compositor_->OnLegacyFlipPresented(shown, sequence, tv_sec, tv_usec);
  }
#else
  (void)shown;
#endif
  // A legacy Present() flip belongs to this backend's own (primary) output, so
  // it always drives vsync.
  DeliverVsyncFromFlip(tv_sec, tv_usec);
}

void DrmBackend::BuildStallDetector() {
  stall_ = std::make_unique<StallDetector>(
      vsync_, session_paused_,
      [this]() {
  // Whichever latch the provider is gating on. Mirrors
  // DrmVsyncProvider::IsSourcePending: with the plane compositor active
  // that is the compositor's, otherwise this backend's own.
#if BUILD_COMPOSITOR
        if (compositor_ && compositor_->planes_active()) {
          return compositor_->ClearStalledFlip();
        }
#endif
        return flip_pending_.exchange(false, std::memory_order_acq_rel);
      },
      "DrmBackend",
      [this]() {
#if BUILD_COMPOSITOR
        return compositor_ && compositor_->planes_active() &&
               compositor_->SceneFencePending();
#else
        return false;
#endif
      },
      shutdown_guard::ExitOnFlipStall);
}

void DrmBackend::SetPlatformTaskRunner(TaskRunner* runner) {
  platform_task_runner_.store(runner, std::memory_order_release);

  // Wire engine+runner into the provider. SetEngine's #210 kick latch drains
  // any baton parked before the runner came up (the engine's first vsync
  // request can race this call at cold start; SubmitBaton parks it when the
  // runner is unwired). Without that drain the first baton is never answered
  // and the app hangs on a black screen (only the HW cursor) until restart.
  vsync_.SetEngine(engine_handle_.load(std::memory_order_acquire), runner);

  // The detector lives on the same io_context as the flip monitor, which is
  // running exactly when the present path has stopped.
  if (runner != nullptr && runner->GetIoContext() != nullptr) {
    stall_->Start(*runner->GetIoContext());
  }
}

void DrmBackend::StopVsyncMonitor() {
  platform_task_runner_.store(nullptr, std::memory_order_release);

  // Cancel before vsync_.Stop(): an async_wait left outstanding keeps the
  // io_context's worker thread from finishing, which is the deadlock the
  // flip-monitor teardown comment below describes.
  stall_->Stop();

  // Drop any parked baton, clear engine/runner, and log the IVI_VSYNC_PROFILE
  // session summary. Any page-flip event the reader drains after this finds the
  // provider cleared and no-ops its DeliverVsync — correct, we're tearing down.
  vsync_.Stop();

  // Motion-to-photon session summary. Runs on the platform thread, the same
  // thread the marshaled RecordInput/RecordPresent tasks execute on.
  if (m2p_enabled_) {
    m2p_.LogSessionSummary("drm");
  }

  // Wait for any in-flight PAGE_FLIP_EVENT to be drained by the card's flip
  // reader (owned by DrmDisplay, still running through our teardown) so
  // ~DrmCompositor → WaitForPendingFlip does not spin. The backend must NOT
  // read the fd itself -- the reader is the single reader for the shared card.
  // Poll the flag with a one-vblank margin, then force-clear if the kernel
  // never fired the event (commit dropped, session paused, ...) so destructors
  // make progress.
  if (flip_pending_.load(std::memory_order_acquire)) {
    constexpr int kDrainTimeoutMs = 100;
    constexpr int kPollSliceMs = 2;
    int elapsed_ms = 0;
    while (elapsed_ms < kDrainTimeoutMs &&
           flip_pending_.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(kPollSliceMs));
      elapsed_ms += kPollSliceMs;
    }
    if (flip_pending_.load(std::memory_order_acquire)) {
      ihs::log::warn(
          "[DrmBackend] StopVsyncMonitor: flip event never arrived, "
          "force-clearing flip_pending_ to unblock destructors");
      flip_pending_.store(false, std::memory_order_release);
      if (drm_display_ != nullptr) {
        drm_display_->WakeFlipDrain();
      }
#if BUILD_COMPOSITOR
      if (compositor_) {
        compositor_->OnFlipComplete();
      }
#endif
    }
  }
}

bool DrmBackend::RasterDrainEnabled() {
  static const bool enabled = []() {
    const char* env = std::getenv("IVI_DRM_RASTER_DRAIN");
    // On by default — validated across 6 platforms / 5 GPU vendors (no
    // regression, no deadlock, pause/resume + teardown clean). The only opt-out
    // is an explicit "0"; anything else (incl. unset) enables it.
    return env == nullptr || std::string_view(env) != "0";
  }();
  return enabled;
}

bool DrmBackend::WaitForPendingFlip() const {
  using namespace std::chrono_literals;
  // Actively drain this flip's PAGE_FLIP_EVENT rather than passively waiting
  // for the card's reader thread to do it. That thread is unprioritized, so
  // under heavy raster load (software GL on a GPU-less board) it can be
  // CPU-starved and miss the deadline below -- leaving flip_pending_ set so the
  // next drmModePageFlip returns EBUSY, and every subsequent flip cascades. We
  // submitted the flip, we are blocked on it, so we drain it ourselves; the
  // drain is mutex-serialized with the reader thread (see DrainReadyFlips), so
  // the fd is never read twice. The reader thread still handles idle-time
  // flips.
  //
  // Bounded wait as a hang-guard: on nvidia-drm a flip's PAGE_FLIP_EVENT can go
  // genuinely undelivered, and an unbounded loop would hang Present and
  // ~DrmBackend so the process never exits on SIGTERM. Cap and proceed.
  constexpr auto kFlipWaitTimeout = 100ms;
  const auto deadline = std::chrono::steady_clock::now() + kFlipWaitTimeout;
  while (flip_pending_.load(std::memory_order_acquire)) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      ihs::log::warn(
          "[DrmBackend] WaitForPendingFlip: no flip completion after 100ms; "
          "proceeding (PAGE_FLIP_EVENT likely lost)");
      return true;
    }
    if (drm_display_ != nullptr && RasterDrainEnabled()) {
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
              .count();
      // Blocks up to the remaining budget waiting for the event, then drains
      // it (clearing flip_pending_ via the handler). Falls through to re-check
      // the flag when it returns. If the reader drained this flip first, the
      // waker ends the poll at once instead of burning the budget (#367).
      drm_display_->DrainReadyFlips(static_cast<int>(remaining));
    } else {
      // No drain: wait on the flag alone, in slices, as DrmCompositor does.
      // The reader thread delivers the completion.
      std::this_thread::sleep_for(200us);
    }
  }
  return true;
}

#if BUILD_HUD
bool DrmBackend::HudEnabled() {
  if (!hud_checked_) {
    hud_checked_ = true;
    hud_enabled_ = std::getenv("IVI_HUD") != nullptr || hud_config_enable_;
  }
  return hud_enabled_;
}

DrmBackend::HudOverlay* DrmBackend::EnsureHud(const int64_t view_id) {
  if (!HudEnabled()) {
    return nullptr;
  }
  HudOverlay& overlay = huds_[view_id];
  if (overlay.init_failed) {
    return nullptr;
  }
  if (!overlay.hud) {
    std::string err;
    // GL context is current in present
    overlay.hud = ihs::hud::GlHud::Create(err);
    if (!overlay.hud) {
      overlay.init_failed = true;
      ihs::log::warn("[DrmBackend] view {}: HUD unavailable ({})", view_id,
                     err);
      return nullptr;
    }
    overlay.hud->SetConfig(hud_config_);
    overlay.hud->SetOpen(true);
    ihs::log::info("[DrmBackend] view {}: debug HUD enabled", view_id);
  }
  return &overlay;
}

ihs::hud::HudStats DrmBackend::HudOverlay::NextStats(const uint32_t vrefresh,
                                                     float& dt_s) {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const uint64_t now_ns = static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
                          static_cast<uint64_t>(ts.tv_nsec);
  dt_s = 1.0f / 60.0f;
  if (last_present_ns != 0 && now_ns > last_present_ns) {
    const uint64_t dt = now_ns - last_present_ns;
    dt_s = static_cast<float>(dt) / 1e9f;
    interval_ms[interval_head] = static_cast<float>(dt) / 1e6f;
    interval_head = (interval_head + 1) % interval_ms.size();
    if (interval_count < interval_ms.size()) {
      ++interval_count;
    }
  }
  last_present_ns = now_ns;

  ihs::hud::HudStats stats{};
  if (interval_count > 0) {
    float sum = 0.0f;
    float worst = 0.0f;
    for (uint32_t i = 0; i < interval_count; ++i) {
      sum += interval_ms[i];
      worst = std::max(worst, interval_ms[i]);
    }
    stats.frame_ms = sum / static_cast<float>(interval_count);
    stats.frame_max_ms = worst;
    stats.fps = stats.frame_ms > 0.0f ? 1000.0f / stats.frame_ms : 0.0f;
  }
  stats.target_fps = vrefresh > 0 ? static_cast<float>(vrefresh) : 60.0f;
  return stats;
}

void DrmBackend::MaybeRenderHud(const FlutterLayer** layers, size_t count) {
  HudOverlay* const overlay = EnsureHud(0);
  if (overlay == nullptr) {
    return;
  }
  float dt_s = 0.0f;
  const ihs::hud::HudStats stats = overlay->NextStats(mode_.vrefresh, dt_s);

  std::vector<ihs::hud::HudViewSample> views;
  for (size_t i = 0; layers != nullptr && i < count; ++i) {
    const FlutterLayer* layer = layers[i];
    if (layer != nullptr &&
        layer->type == kFlutterLayerContentTypePlatformView &&
        layer->platform_view != nullptr) {
      views.push_back({layer->platform_view->identifier,
                       static_cast<uint32_t>(layer->size.width),
                       static_cast<uint32_t>(layer->size.height),
                       /*dmabuf=*/false});
    }
  }

  overlay->hud->Render(fb_w_, fb_h_, dt_s, stats, views);
}

unsigned int DrmBackend::RenderHudTexture(const int64_t view_id,
                                          const uint32_t width,
                                          const uint32_t height,
                                          const uint32_t vrefresh) {
  HudOverlay* const overlay = EnsureHud(view_id);
  if (overlay == nullptr) {
    return 0;
  }
  float dt_s = 0.0f;
  const ihs::hud::HudStats stats = overlay->NextStats(vrefresh, dt_s);
  // The plane compositor doesn't pass the layer list here; per-view rows are
  // omitted (frame stats + histogram still show).
  return overlay->hud->RenderOffscreen(width, height, dt_s, stats, {});
}
#endif  // BUILD_HUD

void DrmBackend::LogPresentedFrame() {
  // IVI_DRM_PRESENT_COUNT=1 asks for the heartbeat in any build, which is what
  // taking a throughput figure on a target board needs -- release builds drop
  // the unprompted one.
  //
  // It enables the heartbeat rather than logging every frame, which is where
  // this departs from IVI_DRM_FLIP_TRACE beside it: a line per frame at 60 Hz
  // on the boards this is measured on costs enough to move the number being
  // measured, and every 120th answers the same question without perturbing it.
  static const bool count_trace = []() {
    const char* env = std::getenv("IVI_DRM_PRESENT_COUNT");
    return env != nullptr && std::string_view(env) == "1";
  }();
  // The unprompted heartbeat is a development aid, on the flip heartbeat's
  // terms: debug records are emitted by default, so leaving it on in a release
  // build costs a line every two seconds for the life of the process.
#ifdef NDEBUG
  constexpr bool kHeartbeat = false;
#else
  constexpr bool kHeartbeat = true;
#endif
  const uint64_t n = presented_frame_++;
  // The first frames at info confirm content reached the display; everything
  // after is a heartbeat, and a heartbeat at info never stops.
  if (n < 3) {
    ihs::log::info("[DrmBackend] presented frame {} ({}x{})", n, mode_width(),
                   mode_height());
  } else if ((count_trace || kHeartbeat) && n % 120 == 0) {
    ihs::log::debug("[DrmBackend] presented frame {} ({}x{})", n, mode_width(),
                    mode_height());
  }
}

void DrmBackend::ScheduleDeferredDestroy(std::function<void()> fn) {
  if (!fn) {
    return;
  }
  const std::lock_guard<std::mutex> lock(deferred_destroy_mu_);
  deferred_destroys_.push_back(std::move(fn));
}

void DrmBackend::RunDeferredDestroys() {
  std::vector<std::function<void()>> ready;
  {
    const std::lock_guard<std::mutex> lock(deferred_destroy_mu_);
    ready.swap(deferred_destroys_);
  }
  for (auto& fn : ready) {
    fn();
  }
}

bool DrmBackend::LeaseRevoked() {
  if (!cfg_.lease_revoked || !cfg_.lease_revoked()) {
    return false;
  }
  if (!lease_revoked_logged_.exchange(true, std::memory_order_relaxed)) {
    ihs::log::warn(
        "[DrmBackend] lease revoked — gating presents; the panel stops "
        "updating until the lease is reacquired");
  }
  return true;
}

bool DrmBackend::Present() {
  // Before the gates below: the frees need only the context, which a present
  // has current whether or not it reaches the display.
  RunDeferredDestroys();
  last_present_serial_ = 0;
  last_present_immediate_ = false;
  // Session-pause gate (mirrors DrmCompositor::PresentLayers). While the VT is
  // switched away, scanout is revoked and page flips never complete, so the
  // gbm_surface's buffers are never released. eglSwapBuffers would then block
  // forever in gbm_surface_get_free_buffer, wedging the rasterizer thread —
  // FlutterEngineShutdown can't join it and teardown hangs (SIGKILL). Ack the
  // frame without touching GL/KMS; OnSessionResumed re-modesets and restarts
  // the pacer.
  if (session_paused_.load(std::memory_order_acquire)) {
    return true;
  }
  // Lease-revocation gate. Same shape as the session-pause gate above and for
  // the same reason: the leased KMS objects are gone from this fd's view, so
  // page flips naming them fail and never complete, and eglSwapBuffers would
  // eventually block forever in gbm_surface_get_free_buffer with no buffer ever
  // released -- wedging the rasterizer thread so FlutterEngineShutdown cannot
  // join it. Unlike a VT pause this never resolves on its own: OnSessionResumed
  // has no counterpart until reacquire, so the exit policy is the way out.
  // Ack the frame without touching GL/KMS.
  if (LeaseRevoked()) {
    return true;
  }
  // Reclaim a buffer orphaned by a flip dropped during a VT-switch pause:
  // OnSessionPaused clears flip_pending_, but the in-flight flip's buffer stays
  // locked (its completion event never fires). Release it before swapping, or
  // each pause cycle leaks a locked buffer until the surface starves and
  // eglSwapBuffers blocks forever in gbm_surface_get_free_buffer (rasterizer
  // wedged → teardown SIGKILL). Race-free on the raster thread: flip_pending_
  // is false here, so the platform flip-handler won't touch pending_bo_; the
  // acquire-load pairs with OnLegacyFlipComplete's release-store so we never
  // observe a half-updated pending_bo_.
  if (!flip_pending_.load(std::memory_order_acquire) && pending_bo_) {
    pending_fb_ = 0;
    gbm_surface_release_buffer(gbm_surface_, pending_bo_);
    pending_bo_ = nullptr;
  }
  MaybeCaptureSnapshot();
  // Present-phase breakdown, IVI_DRM_PRESENT_TRACE=1. This is how you decide
  // whether --drm-pipeline-depth needs raising: it splits the flip wait from
  // the work. See "Choosing a pipeline depth" in the backend README.
  static const bool present_trace = []() {
    const char* env = std::getenv("IVI_DRM_PRESENT_TRACE");
    return env != nullptr && std::string_view(env) == "1";
  }();
  const auto now_us = []() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  };
  const int64_t t_enter = present_trace ? now_us() : 0;
  const bool pipelined = cfg_.pipeline_depth >= 2;
  if (pipelined) {
    // Backpressure. With a frame already queued we are holding three buffers
    // -- scanning, flip-pending, and queued -- and the swap below would ask
    // the pool for a fourth. Mesa's gbm blocks for one; vendor allocators do
    // not all agree, and at least one returns success from eglSwapBuffers and
    // then has no front buffer to hand back ("No Front BO found"), which
    // surfaces as a failed present rather than a wait. Waiting here bounds us
    // at three and keeps the swap on a pool that can serve it. The wait is
    // short: the flip it waits on is already in flight, and its completion
    // handler commits the queued frame.
    bool have_queued = false;
    {
      std::lock_guard<std::mutex> lk(queued_flip_mutex_);
      have_queued = queued_bo_ != nullptr;
    }
    if (have_queued && !WaitForPendingFlip()) {
      return false;
    }
  }
  // Depth 1 blocks here until the pending flip lands. Depth 2 does not: the
  // frame is swapped and queued, and the flip-complete handler commits it.
  // The wait is ~93% of Present at depth 1, and it is the whole of the
  // frame's headroom.
  if (!pipelined && !WaitForPendingFlip()) {
    return false;
  }

  // The compositor's fallback has it already.
  if (!UseWindowSurface()) {
    return false;
  }
#if !BUILD_COMPOSITOR
  // A frame the engine rendered upright offscreen goes onto the panel turned,
  // before the cursor is drawn over it.
  if (gl_turn_) {
    gl_turn_->Draw(panel_rotation());
  }
#endif
  // Composite the cursor over the rendered Flutter scene (still in FBO 0's
  // back buffer) before the swap. No-op until the cursor is visible / absent.
  if (gl_cursor_) {
    if (cfg_.rotation != 0) {
      const DisplayRotation rot = panel_rotation();
      gl_cursor_->Draw(fb_w_, fb_h_, &rot);
    } else {
      gl_cursor_->Draw(fb_w_, fb_h_);
    }
  }

#if BUILD_HUD
  // Draw the debug HUD over FBO 0 before the swap. This is the GL-swap path;
  // the plane-compositor path is not covered. No layer list here, so per-view
  // rows are omitted (stats + histogram still show). Rotated, FBO 0 is the
  // panel and the HUD has to turn with the picture, so the GL composite draws
  // it instead (DrmCompositor::PresentViaGlFallback).
  if (cfg_.rotation == 0) {
    MaybeRenderHud(nullptr, 0);
  }
#endif

  const int64_t t_waited = present_trace ? now_us() : 0;
  if (!eglSwapBuffers(egl_display_, egl_surface_)) {
    ihs::log::error("[DrmBackend] eglSwapBuffers: 0x{:x}", eglGetError());
    return false;
  }
  const int64_t t_swapped = present_trace ? now_us() : 0;
  // Logged every 60th frame (about once a second at 60Hz) so the trace can be
  // left on during a real run. `how` distinguishes a frame that reached the
  // CRTC from one handed to the flip handler, which is the depth-2 path.
  const auto trace_present = [&](const char* how) {
    if (!present_trace) {
      return;
    }
    static std::atomic<uint64_t> n{0};
    if ((n.fetch_add(1, std::memory_order_relaxed) % 60) != 0) {
      return;
    }
    const int64_t t_done = now_us();
    ihs::log::info(
        "[DrmBackend] present({}): wait_flip={}us swap={}us rest={}us "
        "total={}us",
        how, t_waited - t_enter, t_swapped - t_waited, t_done - t_swapped,
        t_done - t_enter);
  };

  gbm_bo* next_bo = gbm_surface_lock_front_buffer(gbm_surface_);
  if (!next_bo) {
    ihs::log::error("[DrmBackend] gbm_surface_lock_front_buffer failed");
    return false;
  }

  const uint32_t next_fb = FbForBo(next_bo);
  if (next_fb == 0) {
    gbm_surface_release_buffer(gbm_surface_, next_bo);
    return false;
  }

  // A GL frame taking the CRTC over from the plane compositor finds it already
  // lit by the scene's modeset, and a drmModeSetCrtc would keep the scene's
  // REFLECT_Y on the primary: the reset flip below is the modeset it needs.
  if (!mode_set_ && reset_primary_ == 0) {
    // A resume re-modesets from this fresh buffer (mode_set_ was cleared in
    // OnSessionResumed). Release the pre-pause scanout buffer first, or it
    // leaks when overwritten below — another per-cycle starvation source.
    // Null at the first-ever modeset, so a no-op there.
    if (current_bo_) {
      gbm_surface_release_buffer(gbm_surface_, current_bo_);
    }
    current_bo_ = next_bo;
    current_fb_ = next_fb;
    if (!SetInitialMode()) {
      return false;
    }
    last_present_serial_ = ++present_serial_;
    last_present_immediate_ = true;
    RecordFlipComplete();
    LogPresentedFrame();
    // Mirror the compositor's first-commit drain: drmModeSetCrtc produces no
    // PAGE_FLIP_EVENT, so the next baton (Flutter requested it after the first
    // OnVsync) would sit parked unfired. Drain it now via the provider;
    // subsequent batons go through the normal PageFlipHandler path.
    (void)vsync_.DeliverParkedBaton();
    return true;
  }

  if (pipelined) {
    // A flip is still in flight, so KMS will not take another. Hand the frame
    // to the flip-complete handler and return -- this is the whole point of
    // depth 2. If a queued frame is already waiting, the engine has produced
    // two frames inside one scanout; drop back to waiting so we never hold
    // more than one, which also bounds the buffers we keep locked.
    bool queued = false;
    {
      std::lock_guard<std::mutex> lk(queued_flip_mutex_);
      // A frame that hands the CRTC back, or any once flips are atomic,
      // flips here, not from the flip handler, which only does legacy flips.
      if (flip_pending_.load(std::memory_order_acquire) &&
          queued_bo_ == nullptr && reset_primary_ == 0 &&
          atomic_primary_ == 0) {
        queued_bo_ = next_bo;
        queued_fb_ = next_fb;
        queued_serial_ = ++present_serial_;
        last_present_serial_ = queued_serial_;
        queued = true;
      }
    }
    if (queued) {
      trace_present("queued");
      // Counted here rather than when the flip handler dequeues it: this is the
      // frame the engine produced, and the handler flips it on the next vblank
      // without a Present of its own.
      LogPresentedFrame();
      return true;
    }
    if (flip_pending_.load(std::memory_order_acquire) &&
        !WaitForPendingFlip()) {
      return false;
    }
  }

  if (cfg_.debug_backend) {
    flip_submit_ns_ = LibFlutterEngine->GetCurrentTime();
  }
  // Publish everything the flip reader reads BEFORE the ioctl, not after. All
  // three of these flips are NONBLOCK, so OnLegacyFlipComplete can run before
  // this thread gets back: it would otherwise promote a stale pending_bo_
  // (nullptr on the first frame) into current_bo_, leaving the real scanout BO
  // parked and holding a gbm buffer for an extra flip, and OnFlipEvent would
  // report the previous pending_serial_. Saved so a failed flip can put the
  // previous values back (#649).
  gbm_bo* const prev_bo = pending_bo_;
  const uint32_t prev_fb = pending_fb_;
  const uint64_t prev_pending_serial = pending_serial_;
  const uint64_t prev_last_serial = last_present_serial_;
  pending_bo_ = next_bo;
  pending_fb_ = next_fb;
  pending_serial_ = ++present_serial_;
  last_present_serial_ = pending_serial_;
  ScopedFlipArm arm(flip_pending_, vsync_, /*nonblocking=*/true,
                    /*drives_vsync=*/true, /*mirror_source_pending=*/false);

  int flip_rc = 0;
  if (reset_primary_ != 0) {
    flip_rc = FlipResettingPlanes(next_fb);
  } else if (atomic_primary_ != 0) {
    flip_rc = FlipAtomically(next_fb, atomic_primary_, {});
  } else {
    flip_rc = drmModePageFlip(drm_dev_->fd(), crtc_id_, next_fb,
                              DRM_MODE_PAGE_FLIP_EVENT,
                              static_cast<IFlipSink*>(this)) == 0
                  ? 0
                  : errno;
  }
  if (flip_rc != 0) {
    ihs::log::warn("[DrmBackend] page flip: {}", std::strerror(flip_rc));
    // Put back what the kernel did not take, before freeing the buffer those
    // fields would otherwise still name. present_serial_ keeps its bump: it is
    // monotonic and a gap in it costs nothing.
    pending_bo_ = prev_bo;
    pending_fb_ = prev_fb;
    pending_serial_ = prev_pending_serial;
    last_present_serial_ = prev_last_serial;
    arm.Abort();  // disarm and hand the baton back before the frees
    gbm_surface_release_buffer(gbm_surface_, next_bo);
    return false;
  }

#if defined(UNIT_TEST)
  // The flip is in flight and nothing has been published after the ioctl. A
  // test blocks here until the completion has been dispatched, which is the
  // order that used to leave a stale latch behind.
  if (on_commit_returned_) {
    on_commit_returned_();
  }
#endif

  // The kernel now owns next_bo/next_fb until the page-flip-complete event
  // fires. current_bo_/current_fb_ remain the live scanout until then.
  arm.Commit();
  trace_present("flipped");
  LogPresentedFrame();
  return true;
}

void DrmBackend::ResetPlanesOnNextFlip(const uint32_t primary,
                                       std::vector<uint32_t> overlays) {
  reset_primary_ = primary;
  reset_overlays_ = std::move(overlays);
  planes_handed_back_ = false;
}

int DrmBackend::FlipResettingPlanes(const uint32_t fb) {
  const uint32_t primary = std::exchange(reset_primary_, 0);
  const std::vector<uint32_t> overlays = std::move(reset_overlays_);
  reset_overlays_.clear();
  const int rc = FlipAtomically(fb, primary, overlays);
  if (rc == 0) {
    atomic_primary_ = primary;
    ihs::log::debug(
        "[DrmBackend] GL frame took the CRTC back from the plane compositor "
        "(primary {} at ROTATE_0, {} overlay(s) off)",
        primary, overlays.size());
  }
  planes_handed_back_ = rc == 0;
  return rc;
}

int DrmBackend::FlipAtomically(const uint32_t fb,
                               const uint32_t primary,
                               const std::vector<uint32_t>& overlays) {
  const int fd = drm_dev_->fd();
  drm::PropertyStore props;
  if (auto r = props.cache_properties(fd, primary, DRM_MODE_OBJECT_PLANE); !r) {
    return EINVAL;
  }
  for (const uint32_t id : overlays) {
    (void)props.cache_properties(fd, id, DRM_MODE_OBJECT_PLANE);
  }
  drm::AtomicRequest req(*drm_dev_);
  if (!req.valid()) {
    return ENOMEM;
  }
  auto set = [&](const uint32_t obj, const char* name, const uint64_t value) {
    auto pid = props.property_id(obj, name);
    return pid && req.add_property(obj, *pid, value).has_value();
  };
  // The frame fills the fb, as drmModeSetCrtc and drmModePageFlip scan it.
  if (!set(primary, "FB_ID", fb) || !set(primary, "CRTC_ID", crtc_id_) ||
      !set(primary, "SRC_X", 0) || !set(primary, "SRC_Y", 0) ||
      !set(primary, "SRC_W", static_cast<uint64_t>(fb_w_) << 16) ||
      !set(primary, "SRC_H", static_cast<uint64_t>(fb_h_) << 16) ||
      !set(primary, "CRTC_X", 0) || !set(primary, "CRTC_Y", 0) ||
      !set(primary, "CRTC_W", fb_w_) || !set(primary, "CRTC_H", fb_h_)) {
    return EINVAL;
  }
  // Optional: a primary without the property was never rotated.
  (void)set(primary, "rotation", DRM_MODE_ROTATE_0);
  for (const uint32_t id : overlays) {
    (void)set(id, "FB_ID", 0);
    (void)set(id, "CRTC_ID", 0);
  }
  auto r = req.commit(DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK,
                      static_cast<IFlipSink*>(this));
  if (!r) {
    return r.error().value() != 0 ? r.error().value() : EIO;
  }
  mode_set_ = true;
  return 0;
}

void DrmBackend::Resize(size_t /*index*/,
                        Engine* /*engine*/,
                        int32_t /*w*/,
                        int32_t /*h*/) {
  // DRM/KMS mode is fixed at the connector; the engine is driven by the initial
  // mode resolution. Runtime mode switches are not supported in this phase.
}

#if !BUILD_COMPOSITOR
void DrmBackend::ConfigureTurn(FlutterOpenGLRendererConfig& gl) {
  if (cfg_.rotation == 0) {
    return;
  }
  // The engine turns the root surface itself through surface_transformation,
  // which costs nothing extra. Only Skia honors it: Impeller's GL surface
  // ignores it and renders upright without a word. And it starts the turned
  // picture at the surface's origin, so it serves a picture that fills the
  // panel, which is every extent the mode gives when no --width/--height was
  // asked for. Anything else is rendered offscreen and turned at present.
  const bool impeller = ihs::engine_switches::ImpellerActive();
  const bool sized = cfg_.width.has_value() || cfg_.height.has_value();
  if (!impeller && !sized && panel_rotation().fills_panel()) {
    gl.surface_transformation = [](void* user_data) -> FlutterTransformation {
      const DisplayRotation::Affine m =
          BackendFromState(user_data)->panel_rotation().Turn();
      FlutterTransformation t{};
      t.scaleX = m.a;
      t.skewX = m.c;
      t.transX = m.tx;
      t.skewY = m.b;
      t.scaleY = m.d;
      t.transY = m.ty;
      t.pers2 = 1.0;
      return t;
    };
    ihs::log::info("[DrmBackend] rotation {}: the engine turns the picture",
                   cfg_.rotation);
    return;
  }
  gl_turn_ = std::make_unique<homescreen::GlTurn>();
  gl.fbo_callback = [](void* user_data) -> uint32_t {
    auto* b = BackendFromState(user_data);
    return b->gl_turn_->Fbo(b->render_w_, b->render_h_);
  };
  ihs::log::info(
      "[DrmBackend] rotation {}: turned at present, one {}x{} draw a frame "
      "({})",
      cfg_.rotation, fb_w_, fb_h_,
      impeller ? "Impeller does not turn its surface"
               : "a configured width/height, which the engine's turn cannot "
                 "center");
}

#if defined(UNIT_TEST)
uint32_t DrmBackend::TurnFramebufferForTest() {
  return gl_turn_ ? gl_turn_->Fbo(render_w_, render_h_) : 0;
}
#endif
#endif

FlutterRendererConfig DrmBackend::GetRenderConfig() {
  FlutterRendererConfig config{};
  config.type = kOpenGL;
  config.open_gl.struct_size = sizeof(FlutterOpenGLRendererConfig);

  config.open_gl.make_current = [](void* user_data) -> bool {
    return BackendFromState(user_data)->MakeCurrent();
  };
  config.open_gl.clear_current = [](void* user_data) -> bool {
    return BackendFromState(user_data)->ClearCurrent();
  };
  config.open_gl.present = [](void* user_data) -> bool {
    auto* b = BackendFromState(user_data);
    // Consume a latched extent change here, not inside Present(). With the
    // compositor installed the engine never calls this hook;
    // present_view_callback adopts the change instead. It runs after the frame
    // this call acks, so the new extent takes effect on the next one -- the
    // engine is still rendering at the old size until the window metrics
    // NotifyExtentAdopted triggers reach it anyway.
    if (b->ApplyPendingExtentChange()) {
      // The surface this frame was drawn into is gone and the one that
      // replaced it holds undefined pixels, so swapping it through the
      // re-modeset below would put those on the panel. Ack the frame without
      // presenting -- the same thing the pause gate does -- and let the frame
      // the new window metrics trigger be the first one presented at the new
      // extent.
      return true;
    }
#if BUILD_COMPOSITOR
    // When the plane compositor owns scanout, DrmCompositor::PresentLayers
    // has already committed the frame atomically — the engine's renderer
    // .present call is a stale no-op for this path. Doing eglSwapBuffers
    // + drmModePageFlip here would collide with the atomic commit on the
    // same CRTC. Only run the legacy Present when planes aren't active
    // (fallback latched or probe disabled planes in the first place).
    if (b->compositor_ && b->compositor_->planes_active()) {
      return true;
    }
#endif
    return b->Present();
  };
  config.open_gl.fbo_callback = [](void* /*user_data*/) -> uint32_t {
    return 0;  // window FBO
  };
  config.open_gl.make_resource_current = [](void* user_data) -> bool {
    return BackendFromState(user_data)->MakeResourceCurrent();
  };
  config.open_gl.fbo_reset_after_present = false;
#if BUILD_COMPOSITOR
  if (UsesRootSurface()) {
    ConfigureRootSurface(config.open_gl);
  }
#else
  ConfigureTurn(config.open_gl);
#endif
  config.open_gl.gl_proc_resolver = [](void* /*userdata*/,
                                       const char* name) -> void* {
    return GlProcessResolver::GetInstance().process_resolver(name);
  };
  // Plugins that draw into a Flutter Texture (video_player, camera) hand
  // their frames over through this callback; without it they never show.
  config.open_gl.gl_external_texture_frame_callback =
      [](void* user_data, const int64_t texture_id, const size_t width,
         const size_t height, FlutterOpenGLTexture* texture_out) -> bool {
    const auto* state = static_cast<FlutterDesktopEngineState*>(user_data);
    if (!state->texture_registrar) {
      return false;
    }
    return PopulateExternalGlTextureFrame(
        state->texture_registrar.get(), texture_id, width, height, texture_out);
  };
  return config;
}

#if BUILD_COMPOSITOR
bool DrmBackend::UsesRootSurface() const {
  return cfg_.compositor == drm_config::Compositor::kRoot &&
         !ihs::engine_switches::ImpellerActive() && extra_outputs_.empty();
}

void DrmBackend::ConfigureRootSurface(FlutterOpenGLRendererConfig& gl) {
  root_ = std::make_unique<RootSurface>();
  root_->compositor = LayerCompositorConfig();
  gl.make_current = [](void* user_data) -> bool {
    auto* b = BackendFromState(user_data);
    b->compositor_->OnDrawStart();
    return b->MakeCurrent();
  };
  gl.present = nullptr;
  gl.fbo_callback = nullptr;
  gl.fbo_reset_after_present = true;  // the next frame has another buffer
  gl.fbo_with_frame_info_callback =
      [](void* user_data, const FlutterFrameInfo* info) -> uint32_t {
    return BackendFromState(user_data)->BeginRootFrame(
        {static_cast<double>(info->size.width),
         static_cast<double>(info->size.height)});
  };
  gl.populate_existing_damage = [](void* user_data, const intptr_t /*fbo*/,
                                   FlutterDamage* damage) {
    damage->num_rects = 1;
    damage->damage = const_cast<FlutterRect*>(
        &BackendFromState(user_data)->RootFrameDamage());
  };
  gl.present_with_info = [](void* user_data,
                            const FlutterPresentInfo* info) -> bool {
    return BackendFromState(user_data)->PresentRootFrame(*info);
  };
}

uint32_t DrmBackend::BeginRootFrame(const FlutterSize& size) {
  if (root_->store.has_value()) {
    if (root_->size.width == size.width && root_->size.height == size.height) {
      return root_->store->open_gl.framebuffer.name;
    }
    ReleaseRootStore();
  }
  if (size.width < 1 || size.height < 1) {
    return 0;
  }
  if (root_->size.width != size.width || root_->size.height != size.height) {
    root_->damage.Clear();
    root_->size = size;
  }
  FlutterBackingStoreConfig config{};
  config.struct_size = sizeof(config);
  config.size = size;
  FlutterBackingStore store{};
  store.struct_size = sizeof(store);
  if (!root_->compositor.create_backing_store_callback(
          &config, &store, root_->compositor.user_data)) {
    ihs::log::error("[DrmBackend] no buffer for the root surface; frame lost");
    return 0;
  }
  root_->store = store;
  return store.open_gl.framebuffer.name;
}

const FlutterRect& DrmBackend::RootFrameDamage() {
  // By buffer, not by FBO: one FBO serves all of a store's buffers.
  root_->existing =
      root_->store.has_value()
          ? root_->damage.Begin(DrmCompositor::BufferOf(*root_->store),
                                root_->size)
          : FlutterRect{0, 0, root_->size.width, root_->size.height};
  return root_->existing;
}

bool DrmBackend::PresentRootFrame(const FlutterPresentInfo& info) {
  if (!root_->store.has_value()) {
    return false;
  }
  FlutterRect frame{0, 0, root_->size.width, root_->size.height};
  if (info.frame_damage.num_rects == 1 && info.frame_damage.damage != nullptr) {
    frame = info.frame_damage.damage[0];
  }
  root_->damage.Presented(DrmCompositor::BufferOf(*root_->store), frame);

  FlutterLayer layer{};
  layer.struct_size = sizeof(layer);
  layer.type = kFlutterLayerContentTypeBackingStore;
  layer.backing_store = &*root_->store;
  layer.size = root_->size;
  const FlutterLayer* layers[] = {&layer};
  FlutterPresentViewInfo view{};
  view.struct_size = sizeof(view);
  view.layers = layers;
  view.layers_count = 1;
  view.user_data = root_->compositor.user_data;
  const bool shown = root_->compositor.present_view_callback(&view);
  ReleaseRootStore();
  return shown;
}

void DrmBackend::ReleaseRootStore() {
  if (root_ != nullptr && root_->store.has_value()) {
    root_->compositor.collect_backing_store_callback(
        &*root_->store, root_->compositor.user_data);
    root_->store.reset();
  }
}
#endif

FlutterCompositor DrmBackend::GetCompositorConfig() {
#if BUILD_COMPOSITOR
  if (UsesRootSurface()) {
    ihs::log::info(
        "[DrmBackend] --drm-compositor=root: Flutter redraws only what "
        "changed; platform views are not shown");
    FlutterCompositor none{};
    none.struct_size = sizeof(none);
    return none;
  }
  if (cfg_.compositor == drm_config::Compositor::kRoot) {
    ihs::log::warn(
        "[DrmBackend] --drm-compositor=root does not apply {}; using auto",
        extra_outputs_.empty() ? "under Impeller, which redraws every frame"
                               : "with more than one output");
  }
  return LayerCompositorConfig();
}

FlutterCompositor DrmBackend::LayerCompositorConfig() {
#endif
  FlutterCompositor compositor{};
  compositor.struct_size = sizeof(FlutterCompositor);
  compositor.user_data = this;

#if BUILD_COMPOSITOR
  // avoid_backing_store_cache = true forces the engine to allocate/pool
  // fresh backing stores each frame, giving us the multi-BO supply the
  // plane-direct scanout path needs. With it false, Flutter reuses a
  // single BO frame-to-frame — fine for a GL fallback that blits into
  // FBO 0 each time, but catastrophic for direct scanout: the kernel
  // may optimize away a "flip to the same FB" and never fire a
  // PAGE_FLIP_EVENT, and even if it does, Flutter renders into the
  // live-scanout BO on the next frame.
  compositor.avoid_backing_store_cache = true;
  compositor.create_backing_store_callback =
      [](const FlutterBackingStoreConfig* config, FlutterBackingStore* out,
         void* user_data) -> bool {
    // Runs on the engine's context, between its draws: see ScopedGlFrameState.
    const homescreen::ScopedGlFrameState engine_gl_state;
    auto* self = static_cast<DrmBackend*>(user_data);
    std::unique_lock<std::mutex> lock(self->outputs_mu_);
    DrmCompositor* target = self->CompositorForView(config->view_id);
    if (target->card() == nullptr) {
      lock.unlock();  // this card is never given up
    }
    return target->CreateBackingStore(config, out);
  };
  compositor.collect_backing_store_callback =
      [](const FlutterBackingStore* store, void* user_data) -> bool {
    // Runs on the engine's context, between its draws: see ScopedGlFrameState.
    const homescreen::ScopedGlFrameState engine_gl_state;
    // Route to the compositor that created the store (each output owns its
    // pool); fall back to the primary if the store carries no owner.
    auto* self = static_cast<DrmBackend*>(user_data);
    DrmCompositor* owner = DrmCompositor::OwnerOf(store);
    if (owner == nullptr) {
      owner = self->compositor_.get();
    }
    std::unique_lock<std::mutex> lock(self->outputs_mu_, std::defer_lock);
    if (owner->card() != nullptr) {
      lock.lock();
    }
    return owner->CollectBackingStore(store);
  };
  // Multi-view present: route per view_id. present_view_callback is
  // mutually exclusive with the deprecated present_layers_callback and is
  // required before FlutterEngineAddView may be used; it also serves the single
  // implicit view (id 0) unchanged.
  compositor.present_view_callback =
      [](const FlutterPresentViewInfo* info) -> bool {
    // Runs on the engine's context, between its draws: see ScopedGlFrameState.
    const homescreen::ScopedGlFrameState engine_gl_state;
    auto* self = static_cast<DrmBackend*>(info->user_data);
    std::unique_lock<std::mutex> lock(self->outputs_mu_);
    self->ReapRetiredCompositorsLocked();
    DrmCompositor* target = self->CompositorForView(info->view_id);
    if (target->card() == nullptr) {
      lock.unlock();
    }
    // With a compositor the engine presents here and never through
    // open_gl.present, so a queued extent change for this backend's own output
    // is adopted here (#985). Added outputs latch theirs in their own
    // compositor. The layers were rendered at the old extent: ack them without
    // presenting, as open_gl.present does, and let the window metrics the
    // change sends bring the first frame at the new one.
    if (target == self->compositor_.get() && self->ApplyPendingExtentChange()) {
      return true;
    }
    return target->PresentView(info->view_id, info->layers, info->layers_count);
  };
#else
  compositor.avoid_backing_store_cache = true;
#endif
  return compositor;
}

#if BUILD_COMPOSITOR
DrmCompositor* DrmBackend::CompositorForView(const int64_t view_id) const {
  if (const auto it = view_outputs_.find(view_id); it != view_outputs_.end()) {
    return it->second;
  }
  // Unknown view id -> the implicit view's compositor on this backend. Keeps a
  // stray present/backing-store call rendering rather than dereferencing null.
  return compositor_.get();
}

void DrmBackend::RegisterViewOutput(const int64_t view_id,
                                    DrmCompositor* compositor) {
  view_outputs_[view_id] = compositor;
}

namespace {

// An additional output's mode: the one @p spec names ([[view.output]] mode),
// else the connector's preferred one, else its first. A spec that cannot be had
// is not fatal, as --drm-mode's is: the display it was written for may have
// been swapped for another.
drmModeModeInfo AdditionalOutputMode(const drmModeConnector* connector,
                                     const std::string& spec,
                                     const std::string_view label) {
  if (!spec.empty()) {
    const auto wanted = ParseModeSpec(spec);
    if (const auto mode =
            wanted ? FindMode(connector, *wanted) : std::nullopt) {
      return *mode;
    }
    ihs::log::warn(
        "[DrmBackend] output '{}': mode '{}' is {}; using the preferred mode",
        label, spec,
        wanted ? "not one it offers" : "not in '<W>x<H>@<R>' form");
  }
  for (int i = 0; i < connector->count_modes; ++i) {
    if ((connector->modes[i].type & DRM_MODE_TYPE_PREFERRED) != 0) {
      return connector->modes[i];
    }
  }
  return connector->modes[0];
}

}  // namespace

bool DrmBackend::ResolveOutputContext(const std::string& connector_name,
                                      const int rotation,
                                      DrmOutputContext& out,
                                      uint32_t& width_mm,
                                      uint32_t& height_mm,
                                      DrmOtherCard* card,
                                      const std::string& mode_spec) {
  const int fd = card != nullptr ? card->fd() : drm_dev_->fd();
  std::vector<uint32_t>& used_crtcs =
      card != nullptr ? card->used_crtcs() : used_crtcs_;
  drmModeRes* res = drmModeGetResources(fd);
  if (res == nullptr) {
    ihs::log::error("[DrmBackend] drmModeGetResources failed: {}",
                    std::strerror(errno));
    return false;
  }
  const auto name_of = [](const drmModeConnector* c) {
    return std::string(ConnectorTypeName(c->connector_type)) + "-" +
           std::to_string(c->connector_type_id);
  };

  drmModeConnector* connector = nullptr;
  for (int i = 0; i < res->count_connectors; ++i) {
    drmModeConnector* c = drmModeGetConnector(fd, res->connectors[i]);
    if (c != nullptr && c->connection == DRM_MODE_CONNECTED &&
        c->count_modes > 0 && name_of(c) == connector_name) {
      connector = c;
      break;
    }
    if (c != nullptr) {
      drmModeFreeConnector(c);
    }
  }
  if (connector == nullptr) {
    ihs::log::error(
        "[DrmBackend] additional output connector '{}' not found or not "
        "connected",
        connector_name);
    drmModeFreeResources(res);
    return false;
  }

  const drmModeModeInfo mode =
      AdditionalOutputMode(connector, mode_spec, connector_name);

  // Pick a CRTC this connector can drive that no other output has claimed.
  uint32_t crtc_id = 0;
  uint32_t crtc_index = 0;
  for (int e = 0; e < connector->count_encoders && crtc_id == 0; ++e) {
    drmModeEncoder* enc = drmModeGetEncoder(fd, connector->encoders[e]);
    if (enc == nullptr) {
      continue;
    }
    for (int c = 0; c < res->count_crtcs; ++c) {
      if ((enc->possible_crtcs & (1u << c)) != 0 &&
          std::find(used_crtcs.begin(), used_crtcs.end(), res->crtcs[c]) ==
              used_crtcs.end()) {
        crtc_id = res->crtcs[c];
        crtc_index = static_cast<uint32_t>(c);
        break;
      }
    }
    drmModeFreeEncoder(enc);
  }

  const uint32_t connector_id = connector->connector_id;
  width_mm = connector->mmWidth;
  height_mm = connector->mmHeight;
  drmModeFreeConnector(connector);
  drmModeFreeResources(res);

  if (crtc_id == 0) {
    ihs::log::error("[DrmBackend] no free CRTC for additional output '{}'",
                    connector_name);
    return false;
  }
  used_crtcs.push_back(crtc_id);
  // The whole mode, turned when rotated, as the primary renders when it is
  // not given a size.
  const Extents ext =
      ExtentsForMode(std::nullopt, std::nullopt, rotation, mode);
  // Another card is probed for its first output, as this one was for the
  // primary: its formats and fences are its own.
  if (card != nullptr && card->resolved() == nullptr) {
    card->SetResolved(std::make_unique<homescreen::driver_probe::Resolved>(
        homescreen::driver_probe::Resolve(fd, connector_id, crtc_id, cfg_)));
    homescreen::driver_probe::LogResolved(*card->resolved());
  }
  out = DrmOutputContext(crtc_id, crtc_index, connector_id, mode, ext.fb_w,
                         ext.fb_h,
                         card != nullptr ? card->resolved() : &resolved(),
                         rotation, ext.render_w, ext.render_h);
  ihs::log::info(
      "[DrmBackend] additional output '{}': connector={} crtc={} mode={}x{}@{} "
      "rotation={}",
      connector_name, connector_id, crtc_id, mode.hdisplay, mode.vdisplay,
      mode.vrefresh, rotation);
  return true;
}

bool DrmBackend::AddOutput(const std::string& connector_name,
                           const int64_t view_id,
                           const int rotation,
                           const std::string& device,
                           const std::string& mode) {
  if (rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270) {
    ihs::log::error(
        "[DrmBackend] output {} not added: rotation {} is not 0, 90, 180 or "
        "270",
        connector_name, rotation);
    return false;
  }
  DrmOtherCard* card = nullptr;
  if (!device.empty() &&
      !homescreen::DrmSession::SameDevice(device, cfg_.drm_device)) {
    // A lease is master over its objects on one card; another is not in it.
    if (cfg_.lease_revoked) {
      ihs::log::warn(
          "[DrmBackend] output {} on {} not added: a lease holds the outputs "
          "of one card",
          connector_name, device);
      return false;
    }
    card = OtherCardFor(device);
    if (card == nullptr) {
      return false;
    }
  }
  DrmOutputContext ctx;
  uint32_t width_mm = 0;
  uint32_t height_mm = 0;
  if (!ResolveOutputContext(connector_name, rotation, ctx, width_mm, height_mm,
                            card, mode)) {
    return false;
  }
  auto compositor = std::make_unique<DrmCompositor>(this, ctx, card);
  // Additional outputs do not drive the engine's single vsync (view 0 does).
  compositor->SetDrivesVsync(false);
  compositor->SetClockViewId(view_id);
  if (compositor_) {
    compositor->CopySurfacesFrom(*compositor_);
  }
  DrmCompositor* raw = compositor.get();
  extra_outputs_.push_back(
      ExtraOutput{view_id, std::move(compositor), ctx.render_width(),
                  ctx.render_height(), connector_name, ctx.connector_id(),
                  rotation, ctx.mode(), width_mm, height_mm});
  extra_outputs_.back().mode_spec = mode;
  view_outputs_[view_id] = raw;
  CreateCursorFor(extra_outputs_.back(), ctx);
#if HAVE_DRM_CAPTURE
  // The capture reads this card's CRTCs.
  if (card == nullptr) {
    capture_extra_.push_back({view_id, ctx.crtc_id()});
  }
#endif
  if (card != nullptr) {
    // Its flips arrive on its own fd; each names the compositor that
    // committed, as on this card.
    card->StartFlipReader(&DrmBackend::UnifiedPageFlipHandler);
    ihs::log::info("[DrmBackend] output {} (view {}) is on {}", connector_name,
                   view_id, card->path());
  }
  return true;
}

void DrmBackend::CreateCursorFor(
    ExtraOutput& output,
    [[maybe_unused]] const DrmOutputContext& out) const {
  if (cfg_.disable_cursor) {
    return;
  }
  DrmCompositor& compositor = *output.compositor;
#if HAVE_DRM_CURSOR
  // The cursor plane only where the kernel moves it without waiting (the
  // legacy ioctls' async update). Committed atomically it would have to be
  // staged into this output's frames, or take its vblanks; drawn into them
  // instead it needs neither.
  DrmOtherCard* const card = compositor.card();
  if (output.gl_cursor) {
    compositor.SetGlCursor(output.gl_cursor.get());
    return;
  }
  auto cursor = homescreen::DrmCursor::Create(
      card != nullptr ? card->device() : *drm_dev_, out.crtc_id(),
      out.connector_id(), out.mode(), out.mode_width(), out.mode_height(),
      output.rotation, cfg_.cursor_theme);
  if (cursor && !cursor->commits_atomically()) {
    // The scene must not turn the plane off under it.
    compositor.ReserveCursorPlane(cursor->plane_id());
    if (output.cursor) {
      output.cursor->Attach(*cursor);  // the seat has a pointer to this one
    } else {
      output.cursor = std::move(cursor);
    }
    return;
  }
  if (output.cursor) {
    ihs::log::warn("[DrmBackend] output '{}': its cursor plane is gone",
                   output.connector_name);
    return;
  }
#endif
  if (!output.gl_cursor) {
    output.gl_cursor = std::make_unique<homescreen::GlCursor>();
  }
  compositor.SetGlCursor(output.gl_cursor.get());
  ihs::log::info("[DrmBackend] output '{}': drawing the cursor into the frame",
                 output.connector_name);
}

homescreen::ViewInput DrmBackend::InputForView(const int64_t view_id) const {
  homescreen::ViewInput input;
  input.view_id = view_id;
  for (const auto& o : extra_outputs_) {
    if (o.view_id != view_id) {
      continue;
    }
    input.width = static_cast<int32_t>(o.width);
    input.height = static_cast<int32_t>(o.height);
    input.rotation = o.rotation;
#if HAVE_DRM_CURSOR
    if (o.cursor) {
      input.cursor = o.cursor.get();
      input.shape_sink = o.cursor.get();
    }
#endif
    if (o.gl_cursor) {
      input.gl_cursor = o.gl_cursor.get();
      input.shape_sink = o.gl_cursor.get();
    }
  }
  return input;
}

DrmOtherCard* DrmBackend::OtherCardFor(const std::string& device) {
  for (const auto& c : other_cards_) {
    if (homescreen::DrmSession::SameDevice(c->path(), device)) {
      return c.get();
    }
  }
  std::string err;
  auto card = DrmOtherCard::Open(device, session_, err);
  if (card == nullptr) {
    ihs::log::error("[DrmBackend] {}", err);
    return nullptr;
  }
  other_cards_.push_back(std::move(card));
  return other_cards_.back().get();
}

std::vector<std::string> DrmBackend::OtherCards() const {
  std::vector<std::string> paths;
  paths.reserve(other_cards_.size());
  for (const auto& c : other_cards_) {
    paths.push_back(c->path());
  }
  return paths;
}

void DrmBackend::ResumeOtherCard(const std::string_view device) {
  bool resumed = false;
  {
    const std::lock_guard<std::mutex> lock(outputs_mu_);
    for (const auto& extra : extra_outputs_) {
      const DrmOtherCard* card = extra.compositor->card();
      if (card != nullptr && card->is_open() &&
          homescreen::DrmSession::SameDevice(card->path(), device)) {
        extra.compositor->OnResume();
        resumed = true;
      }
    }
  }
  if (resumed) {
    ihs::log::info("[DrmBackend] session resumed on {}", device);
    // The primary's resume may have drawn its frame before this card came
    // back; its views need one of their own.
    KickFrameForModeChange();
  }
}

DrmBackend::ExtraOutput* DrmBackend::FindAdditionalOutput(
    const std::string_view connector_name,
    const std::string_view device) {
  // Connector names repeat across cards: match the card as well (#1004).
  const bool this_card = device.empty() || homescreen::DrmSession::SameDevice(
                                               device, cfg_.drm_device);
  const auto it = std::find_if(
      extra_outputs_.begin(), extra_outputs_.end(), [&](const ExtraOutput& o) {
        const DrmOtherCard* card = o.compositor->card();
        if (o.connector_name != connector_name) {
          return false;
        }
        return card == nullptr
                   ? this_card
                   : !this_card && homescreen::DrmSession::SameDevice(
                                       card->path(), device);
      });
  return it != extra_outputs_.end() ? &*it : nullptr;
}

bool DrmBackend::TakePhysicalSize(ExtraOutput& output,
                                  const drmModeConnector& connector) {
  const bool changed = output.width_mm != connector.mmWidth ||
                       output.height_mm != connector.mmHeight;
  output.width_mm = connector.mmWidth;
  output.height_mm = connector.mmHeight;
  return changed;
}

std::optional<DrmBackend::ViewOutputSpec>
DrmBackend::OnAdditionalOutputReconfigured(
    const std::string_view connector_name,
    const std::string_view device) {
  ExtraOutput* const it = FindAdditionalOutput(connector_name, device);
  if (it == nullptr || drm_dev_ == nullptr) {
    return std::nullopt;
  }
  const DrmOtherCard* card = it->compositor->card();
  if (card != nullptr && !card->is_open()) {
    return std::nullopt;  // given up; OnAdditionalOutputReturned takes it
  }
  drmModeConnector* connector = drmModeGetConnector(
      card != nullptr ? card->fd() : drm_dev_->fd(), it->connector_id);
  if (connector == nullptr || connector->connection != DRM_MODE_CONNECTED ||
      connector->count_modes == 0) {
    // Gone or empty: keep driving what we have, as the primary does.
    if (connector != nullptr) {
      drmModeFreeConnector(connector);
    }
    return std::nullopt;
  }
  const drmModeModeInfo mode =
      AdditionalOutputMode(connector, it->mode_spec, it->connector_name);
  const bool size_changed = TakePhysicalSize(*it, *connector);
  drmModeFreeConnector(connector);
  if (const auto changed = RequestAdditionalOutputMode(it->view_id, mode)) {
    return changed;
  }
  return size_changed ? std::optional(SpecFor(*it)) : std::nullopt;
}

std::optional<int64_t> DrmBackend::OnAdditionalOutputRemoved(
    const std::string_view connector_name,
    const std::string_view device) {
  ExtraOutput* const it = FindAdditionalOutput(connector_name, device);
  if (it == nullptr || it->compositor->unplugged()) {
    return std::nullopt;
  }
  it->compositor->SetUnplugged(true);
  ihs::log::info(
      "[DrmBackend] output '{}' (view {}) went away; dropping its frames "
      "until it is back",
      it->connector_name, it->view_id);
  if (DrmOtherCard* card = it->compositor->card(); card != nullptr) {
    ReleaseCardIfUnused(*card);
  }
  return it->view_id;
}

void DrmBackend::ReapRetiredCompositorsLocked() {
  retired_compositors_.erase(
      std::remove_if(retired_compositors_.begin(), retired_compositors_.end(),
                     [](const auto& c) { return !c->HoldsEngineStores(); }),
      retired_compositors_.end());
}

void DrmBackend::ReplaceCompositorLocked(ExtraOutput& output,
                                         const DrmOutputContext& ctx,
                                         const bool unplugged) {
  auto next =
      std::make_unique<DrmCompositor>(this, ctx, output.compositor->card());
  next->SetDrivesVsync(false);
  next->SetClockViewId(output.view_id);
  next->CopySurfacesFrom(*output.compositor);
  next->SetUnplugged(unplugged);
  if (session_paused_.load(std::memory_order_acquire)) {
    next->SetPaused(true);
  }
  view_outputs_[output.view_id] = next.get();
  retired_compositors_.push_back(std::move(output.compositor));
  output.compositor = std::move(next);
}

void DrmBackend::ReleaseCardIfUnused(DrmOtherCard& card) {
  if (!card.is_open() ||
      std::any_of(extra_outputs_.begin(), extra_outputs_.end(),
                  [&card](const ExtraOutput& o) {
                    return o.compositor->card() == &card &&
                           !o.compositor->unplugged();
                  })) {
    return;
  }
  {
    const std::lock_guard<std::mutex> lock(outputs_mu_);
    // The reader goes before anything it could be looking at: an event names
    // the compositor it is for.
    for (const auto& o : extra_outputs_) {
      if (o.compositor->card() == &card) {
        o.compositor->WaitForLastFlip();
      }
    }
    card.StopFlipReader();
    for (auto& o : extra_outputs_) {
      if (o.compositor->card() != &card) {
        continue;
      }
#if HAVE_DRM_CURSOR
      if (o.cursor) {
        o.cursor->Detach();
      }
#endif
      o.compositor->DetachFromCard();
      // Frames of its view go on being drawn into buffers no card has.
      const Extents ext =
          ExtentsForMode(std::nullopt, std::nullopt, o.rotation, o.mode);
      ReplaceCompositorLocked(
          o,
          DrmOutputContext(0, 0, 0, o.mode, ext.fb_w, ext.fb_h, card.resolved(),
                           o.rotation, ext.render_w, ext.render_h),
          /*unplugged=*/true);
      if (o.gl_cursor) {
        o.compositor->SetGlCursor(o.gl_cursor.get());
      }
    }
  }
  card.Close();
  ihs::log::info("[DrmBackend] released {}: none of its outputs is connected",
                 card.path());
  // The frame that frees what was retired.
  KickFrameForModeChange();
}

bool DrmBackend::ReacquireCard(ExtraOutput& output) {
  DrmOtherCard& card = *output.compositor->card();
  if (std::string err; !card.Reopen(err)) {
    ihs::log::warn(
        "[DrmBackend] output '{}' (view {}) is back, but its card is not to be "
        "had: {}. Trying again at the next connector event",
        output.connector_name, output.view_id, err);
    return false;
  }
  DrmOutputContext ctx;
  if (!ResolveOutputContext(output.connector_name, output.rotation, ctx,
                            output.width_mm, output.height_mm, &card,
                            output.mode_spec)) {
    ReleaseCardIfUnused(card);
    return false;
  }
  output.mode = ctx.mode();
  output.width = ctx.render_width();
  output.height = ctx.render_height();
  output.connector_id = ctx.connector_id();
  {
    const std::lock_guard<std::mutex> lock(outputs_mu_);
    ReplaceCompositorLocked(output, ctx, /*unplugged=*/false);
    CreateCursorFor(output, ctx);
  }
  card.StartFlipReader(&DrmBackend::UnifiedPageFlipHandler);
  ihs::log::info("[DrmBackend] output '{}' (view {}) is back on {}",
                 output.connector_name, output.view_id, card.path());
  return true;
}

std::optional<DrmBackend::ViewOutputSpec>
DrmBackend::OnAdditionalOutputReturned(const std::string_view connector_name,
                                       const std::string_view device) {
  ExtraOutput* const it = FindAdditionalOutput(connector_name, device);
  if (it == nullptr || !it->compositor->unplugged() || drm_dev_ == nullptr) {
    return std::nullopt;
  }
  const DrmOtherCard* card = it->compositor->card();
  // Given up with its card: no CRTC since, even when an output that came back
  // first has the card open again.
  if (card != nullptr && !it->compositor->has_crtc()) {
    return ReacquireCard(*it) ? std::optional(SpecFor(*it)) : std::nullopt;
  }
  drmModeConnector* connector = drmModeGetConnector(
      card != nullptr ? card->fd() : drm_dev_->fd(), it->connector_id);
  if (connector == nullptr || connector->connection != DRM_MODE_CONNECTED ||
      connector->count_modes == 0) {
    if (connector != nullptr) {
      drmModeFreeConnector(connector);
    }
    return std::nullopt;  // still gone; its next event may bring it
  }
  const drmModeModeInfo mode =
      AdditionalOutputMode(connector, it->mode_spec, it->connector_name);
  TakePhysicalSize(*it, *connector);
  drmModeFreeConnector(connector);
  // Whatever the CRTC was left doing, the next commit re-establishes it, as
  // after a session resume; then the gate opens.
  it->compositor->OnResume();
  it->compositor->SetUnplugged(false);
  ihs::log::info("[DrmBackend] output '{}' (view {}) is back",
                 it->connector_name, it->view_id);
  // A new mode is adopted at its next present; the same one needs nothing.
  if (const auto changed = RequestAdditionalOutputMode(it->view_id, mode)) {
    return changed;
  }
  return SpecFor(*it);
}

std::optional<DrmBackend::ViewOutputSpec>
DrmBackend::RequestAdditionalOutputMode(const int64_t view_id,
                                        const drmModeModeInfo& mode) {
  const auto it = std::find_if(
      extra_outputs_.begin(), extra_outputs_.end(),
      [view_id](const ExtraOutput& o) { return o.view_id == view_id; });
  if (it == extra_outputs_.end() ||
      ClassifyModeChange(mode, it->mode) == ModeChange::kNone) {
    return std::nullopt;
  }
  const Extents ext =
      ExtentsForMode(std::nullopt, std::nullopt, it->rotation, mode);
  ihs::log::info(
      "[DrmBackend] output '{}' (view {}) mode {}x{}@{}Hz -> {}x{}@{}Hz; "
      "adopting on its next present",
      it->connector_name, view_id, it->mode.hdisplay, it->mode.vdisplay,
      it->mode.vrefresh, mode.hdisplay, mode.vdisplay, mode.vrefresh);
  it->compositor->RequestOutputMode(mode, ext.fb_w, ext.fb_h, ext.render_w,
                                    ext.render_h);
  it->mode = mode;
  it->width = ext.render_w;
  it->height = ext.render_h;
  // A refresh-only change resizes nothing, so the engine may have no reason to
  // draw the frame that carries it.
  KickFrameForModeChange();
  return SpecFor(*it);
}

DrmBackend::ViewOutputSpec DrmBackend::SpecFor(const ExtraOutput& o) {
  // Global: see presentation.h on the members this name is hidden by.
  const uint32_t period_ns =
      ::ModeRefreshPeriodNs(o.mode.clock, o.mode.htotal, o.mode.vtotal);
  return ViewOutputSpec{
      o.view_id,
      o.width,
      o.height,
      PhysicalOutputSize{o.mode.hdisplay, o.mode.vdisplay, o.width_mm,
                         o.height_mm},
      period_ns > 0 ? 1e9 / static_cast<double>(period_ns) : 0.0,
      o.connector_name};
}

std::vector<DrmBackend::ViewOutputSpec> DrmBackend::AdditionalViews() const {
  std::vector<ViewOutputSpec> specs;
  specs.reserve(extra_outputs_.size());
  for (const auto& o : extra_outputs_) {
    specs.push_back(SpecFor(o));
  }
  return specs;
}
#else
bool DrmBackend::AddOutput(const std::string& /*connector_name*/,
                           int64_t /*view_id*/,
                           int /*rotation*/,
                           const std::string& /*device*/,
                           const std::string& /*mode*/) {
  return false;
}

homescreen::ViewInput DrmBackend::InputForView(
    const int64_t /*view_id*/) const {
  return {};
}

std::vector<std::string> DrmBackend::OtherCards() const {
  return {};
}

void DrmBackend::ResumeOtherCard(std::string_view /*device*/) {}

std::optional<DrmBackend::ViewOutputSpec>
DrmBackend::OnAdditionalOutputReconfigured(std::string_view /*connector_name*/,
                                           std::string_view /*device*/) {
  return std::nullopt;
}

std::optional<DrmBackend::ViewOutputSpec>
DrmBackend::RequestAdditionalOutputMode(int64_t /*view_id*/,
                                        const drmModeModeInfo& /*mode*/) {
  return std::nullopt;
}

std::optional<int64_t> DrmBackend::OnAdditionalOutputRemoved(
    std::string_view /*connector_name*/,
    std::string_view /*device*/) {
  return std::nullopt;
}

std::optional<DrmBackend::ViewOutputSpec>
DrmBackend::OnAdditionalOutputReturned(std::string_view /*connector_name*/,
                                       std::string_view /*device*/) {
  return std::nullopt;
}

std::vector<DrmBackend::ViewOutputSpec> DrmBackend::AdditionalViews() const {
  return {};
}

void DrmBackend::RegisterViewOutput(int64_t /*view_id*/,
                                    DrmCompositor* /*compositor*/) {}
#endif

#if BUILD_COMPOSITOR
// Every output's compositor knows every platform view: which view shows one
// is up to each frame's layers, and a platform view can be in any view
// (#965). Platform thread, as is AddOutput, which extra_outputs_ grows in.
void DrmBackend::RegisterCompositorSurface(
    const FlutterPlatformViewIdentifier id,
    std::shared_ptr<ICompositorSurface> surface) {
  for (auto& extra : extra_outputs_) {
    extra.compositor->RegisterSurface(id, surface);
  }
  if (compositor_) {
    compositor_->RegisterSurface(id, std::move(surface));
  }
}

void DrmBackend::UnregisterCompositorSurface(FlutterPlatformViewIdentifier id) {
  for (auto& extra : extra_outputs_) {
    extra.compositor->UnregisterSurface(id);
  }
  if (compositor_) {
    compositor_->UnregisterSurface(id);
  }
}

void DrmBackend::ResizeCompositorSurface(FlutterPlatformViewIdentifier id,
                                         int32_t width,
                                         int32_t height) {
  if (compositor_) {
    compositor_->ResizeSurface(id, width, height);
  }
}
#endif

uint32_t DrmBackend::PlatformViewLatchLeadNs() const {
#if BUILD_COMPOSITOR
  return compositor_ ? compositor_->LatchLeadNs() : 0;
#else
  return 0;  // no compositor, so no platform views to take frames from
#endif
}

uint64_t DrmBackend::GetKmsDevice() const {
  struct stat st{};
  if (drm_dev_ == nullptr || ::fstat(drm_dev_->fd(), &st) != 0 ||
      !S_ISCHR(st.st_mode)) {
    return 0;
  }
  return static_cast<uint64_t>(st.st_rdev);
}

bool DrmBackend::GetEglContext(BackendEglContext* out) const {
  if (!out) {
    return false;
  }
  out->display = egl_display_;
  out->config = egl_config_;
  out->share_context = egl_context_;
  out->gbm_device = gbm_device_;
  return true;
}

FlutterEngineResult DrmBackend::ScheduleFrameOnPlatform(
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
      ihs::log::warn("[DrmBackend] ScheduleFrame failed (rc={})",
                     static_cast<int>(r));
    }
  });
  return kSuccess;
}
