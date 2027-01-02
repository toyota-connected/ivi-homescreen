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

#include "backend/drm_kms_egl/drm_compositor.h"
#include "backend/drm_kms_egl/plane_hand_back.h"
#include "logging/logging.h"

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <drm_fourcc.h>
#include <drm_mode.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <drm-cxx/core/format.hpp>
#include <drm-cxx/scene/external_dma_buf_pool.hpp>
#include <drm-cxx/sync/fence.hpp>

#include "backend/common/repaint_window.h"
#include "backend/common/sync_file_time.h"
#include "backend/drm_kms_egl/driver_probe.h"
#include "backend/drm_kms_egl/drm_backend.h"
#include "backend/drm_kms_egl/drm_cursor.h"
#include "backend/drm_kms_egl/drm_other_card.h"
#include "backend/drm_kms_egl/gl_cursor.h"
#include "backend/drm_kms_egl/scene_layer_source_gl.h"
#include "backend/wayland_egl/egl_backing_store.h"
#include "display/drm_display.h"
#include "drm-cxx/src/display/connector_info.hpp"  // ColorimetryInfo / Chromaticity
#include "drm-cxx/src/display/hdr_metadata.hpp"  // HdrSourceMetadata / TransferFunction
#include "drm-cxx/src/modeset/atomic.hpp"
#include "engine_switches.h"
#include "ihs/platform_view.h"
#include "libflutter_engine.h"
#include "logging.h"
#include "profiling/frame_profile.h"
#include "shutdown_guard.h"
#include "view/compositor_surface_interface.h"
#include "view/layer_scanout.h"
#include "view/paint_region.h"
#include "view/platform_view_geometry.h"
#include "vsync/frame_clock.h"

namespace {

// Put back whatever EGL context was current on this thread when it was made,
// if something in between changed it.
//
// The scene composites a layer no plane can take on a GL context of its own,
// which it brings up inside test() or commit() on the calling thread -- the
// raster thread, where the engine's context is current -- and does not restore
// ours afterwards. With a software renderer it then tears its own down again,
// leaving no context current at all, and the next eglSwapBuffers fails with
// EGL_BAD_SURFACE; with a hardware one, our following GL calls go to its
// context instead of ours.
class EglCurrentGuard {
 public:
  EglCurrentGuard()
      : display_(eglGetCurrentDisplay()),
        draw_(eglGetCurrentSurface(EGL_DRAW)),
        read_(eglGetCurrentSurface(EGL_READ)),
        context_(eglGetCurrentContext()) {}
  ~EglCurrentGuard() {
    if (eglGetCurrentContext() == context_ &&
        eglGetCurrentSurface(EGL_DRAW) == draw_ &&
        eglGetCurrentSurface(EGL_READ) == read_) {
      return;
    }
    if (display_ == EGL_NO_DISPLAY) {
      return;  // nothing was current; nothing to restore
    }
    if (eglMakeCurrent(display_, draw_, read_, context_) != EGL_TRUE) {
      ihs::log::warn(
          "[DrmCompositor] restoring the EGL context after a scene call "
          "failed (0x{:x})",
          eglGetError());
    }
  }
  EglCurrentGuard(const EglCurrentGuard&) = delete;
  EglCurrentGuard& operator=(const EglCurrentGuard&) = delete;

 private:
  EGLDisplay display_;
  EGLSurface draw_;
  EGLSurface read_;
  EGLContext context_;
};

}  // namespace

static_assert(kDrmRotate0 == DRM_MODE_ROTATE_0 &&
                  kDrmRotate90 == DRM_MODE_ROTATE_90 &&
                  kDrmRotate180 == DRM_MODE_ROTATE_180 &&
                  kDrmRotate270 == DRM_MODE_ROTATE_270 &&
                  kDrmReflectX == DRM_MODE_REFLECT_X,
              "layer_scanout.h rotation bits must match the kernel's");

namespace {

bool AllocDebug() {
  static const bool enabled = std::getenv("DRM_ALLOC_DEBUG") != nullptr;
  return enabled;
}

// ES3 core enums (the NV / ANGLE extension variants share the values), which
// the ES2 headers this file builds against do not define.
constexpr GLenum kReadFramebuffer = 0x8CA8;
constexpr GLenum kDrawFramebuffer = 0x8CA9;

// Map the ABI's container colorimetry (IhsColorSpace/IhsColorRange, carried on
// the platform view's Dmabuf) to the drm-cxx plane CSC. DEFAULT -> nullopt lets
// LayerScene write its own default (BT.709 / limited). Only meaningful for YUV
// frames; RGB layers leave color_encoding/range unset.
std::optional<drm::planes::ColorEncoding> ToColorEncoding(uint8_t color_space) {
  switch (color_space) {
    case IHS_COLOR_SPACE_BT601:
      return drm::planes::ColorEncoding::BT_601;
    case IHS_COLOR_SPACE_BT709:
      return drm::planes::ColorEncoding::BT_709;
    case IHS_COLOR_SPACE_BT2020:
      return drm::planes::ColorEncoding::BT_2020;
    default:
      return std::nullopt;
  }
}

std::optional<drm::planes::ColorRange> ToColorRange(uint8_t color_range) {
  switch (color_range) {
    case IHS_COLOR_RANGE_FULL:
      return drm::planes::ColorRange::Full;
    case IHS_COLOR_RANGE_LIMITED:
      return drm::planes::ColorRange::Limited;
    default:
      return std::nullopt;
  }
}

// Map the frame's HDR static metadata (mirrored IhsHdrMetadata, valid only when
// Dmabuf::has_hdr) to drm-cxx's HdrSourceMetadata for the connector's
// HDR_OUTPUT_METADATA. Primaries are 0.00002-unit uint16 -> CIE xy float;
// luminances clamp to the CTA-861.3 uint16 fields.
drm::display::HdrSourceMetadata ToHdrSourceMetadata(
    const ICompositorSurface::Dmabuf::HdrMetadata& h) {
  drm::display::HdrSourceMetadata out{};
  // IhsTransfer: 2=HLG, otherwise PQ (has_hdr implies PQ or HLG).
  out.eotf = h.transfer == 2 ? drm::display::TransferFunction::Bt2100Hlg
                             : drm::display::TransferFunction::SmpteSt2084Pq;
  const auto xy = [](uint16_t v) { return static_cast<float>(v) * 0.00002F; };
  out.display_primaries.red = {xy(h.display_primaries_x[0]),
                               xy(h.display_primaries_y[0])};
  out.display_primaries.green = {xy(h.display_primaries_x[1]),
                                 xy(h.display_primaries_y[1])};
  out.display_primaries.blue = {xy(h.display_primaries_x[2]),
                                xy(h.display_primaries_y[2])};
  out.display_primaries.white = {xy(h.white_point_x), xy(h.white_point_y)};
  const auto clamp16 = [](uint32_t v) {
    return static_cast<uint16_t>(v > 0xFFFFU ? 0xFFFFU : v);
  };
  out.max_display_mastering_luminance =
      clamp16(h.max_display_mastering_luminance);
  out.min_display_mastering_luminance =
      clamp16(h.min_display_mastering_luminance);
  out.max_content_light_level = h.max_content_light_level;
  out.max_frame_average_light_level = h.max_frame_average_light_level;
  return out;
}

// The planar/packed YUV fourccs a video producer submits — so the scene
// allocator prefers an overlay plane with the best YUV coverage (ContentType::
// Video) and applies the plane CSC. RGB frames stay Generic.
bool IsYuvFourcc(uint32_t fourcc) {
  switch (fourcc) {
    case DRM_FORMAT_NV12:
    case DRM_FORMAT_NV21:
    case DRM_FORMAT_NV16:
    case DRM_FORMAT_P010:
    case DRM_FORMAT_P016:
    case DRM_FORMAT_YUYV:
    case DRM_FORMAT_UYVY:
      return true;
    default:
      return false;
  }
}

// Per-frame composite profiling (IVI_DRM_PROFILE, or the IVI_PROFILE umbrella).
// When enabled, the PresentFramed hot path samples a few fence-post timestamps
// and accumulates per-stage means/maxes; every kProfileWindow frames the
// rolling stats get logged and the accumulators reset. clock_gettime is
// single-digit-ns on modern x86 so the overhead is negligible relative to the
// work being measured. Gated via FrameProfile::Enabled so IVI_PROFILE turns it
// on alongside every other backend's profile (IVI_WL/VK/SW/VSYNC_PROFILE).
bool ProfileEnabled() {
  static const bool enabled =
      profiling::FrameProfile::Enabled("IVI_DRM_PROFILE");
  return enabled;
}

uint64_t NsNow() {
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
         static_cast<uint64_t>(ts.tv_nsec);
}

constexpr uint32_t kProfileWindow = 60;

struct FrameProfile {
  // Accumulated nanoseconds across the last kProfileWindow frames.
  uint64_t wait_sum_ns{0};
  uint64_t compose_sum_ns{0};
  uint64_t test_sum_ns{0};
  uint64_t commit_sum_ns{0};
  uint64_t total_sum_ns{0};
  // Worst single frame seen in this window.
  uint64_t wait_max_ns{0};
  uint64_t compose_max_ns{0};
  uint64_t test_max_ns{0};
  uint64_t commit_max_ns{0};
  uint64_t total_max_ns{0};
  uint32_t frames{0};

  void account(uint64_t wait,
               uint64_t compose,
               uint64_t test,
               uint64_t commit,
               uint64_t total) {
    wait_sum_ns += wait;
    compose_sum_ns += compose;
    test_sum_ns += test;
    commit_sum_ns += commit;
    total_sum_ns += total;
    if (wait > wait_max_ns)
      wait_max_ns = wait;
    if (compose > compose_max_ns)
      compose_max_ns = compose;
    if (test > test_max_ns)
      test_max_ns = test;
    if (commit > commit_max_ns)
      commit_max_ns = commit;
    if (total > total_max_ns)
      total_max_ns = total;
    ++frames;
  }

  void reset() {
    wait_sum_ns = compose_sum_ns = test_sum_ns = commit_sum_ns = total_sum_ns =
        0;
    wait_max_ns = compose_max_ns = test_max_ns = commit_max_ns = total_max_ns =
        0;
    frames = 0;
  }
};

// Whether the plane's `rotation` property offers `reflect-y`.  From the plane
// list, which has read it already.
bool PlaneSupportsReflectY(const drm::planes::PlaneCapabilities& plane) {
  return (plane.rotation_bits & DRM_MODE_REFLECT_Y) != 0;
}

// One-shot dump of every property on a DRM object, in "name=value
// [flags]" form. Pre-commit snapshot of the pipe state so we can see
// what fbcon/prior session left on the CRTC / planes / connector.
void DumpObjectProps(const int fd,
                     const uint32_t obj_id,
                     const uint32_t obj_type,
                     const char* label) {
  drmModeObjectPropertiesPtr props =
      drmModeObjectGetProperties(fd, obj_id, obj_type);
  if (props == nullptr) {
    ihs::log::error(
        "[DrmCompositor] snapshot {} id={}: getProperties failed (errno={})",
        label, obj_id, errno);
    return;
  }
  ihs::log::debug("[DrmCompositor] snapshot {} id={} ({} props):", label,
                  obj_id, props->count_props);
  for (uint32_t i = 0; i < props->count_props; ++i) {
    drmModePropertyPtr prop = drmModeGetProperty(fd, props->props[i]);
    if (prop == nullptr) {
      continue;
    }
    const uint64_t value = props->prop_values[i];
    auto kind = "RANGE";
    if ((prop->flags & DRM_MODE_PROP_IMMUTABLE) != 0U) {
      kind = "IMMUT";
    } else if ((prop->flags & DRM_MODE_PROP_ENUM) != 0U) {
      kind = "ENUM";
    } else if ((prop->flags & DRM_MODE_PROP_BLOB) != 0U) {
      kind = "BLOB";
    } else if ((prop->flags & DRM_MODE_PROP_BITMASK) != 0U) {
      kind = "BITMASK";
    } else if ((prop->flags & DRM_MODE_PROP_OBJECT) != 0U) {
      kind = "OBJECT";
    } else if ((prop->flags & DRM_MODE_PROP_SIGNED_RANGE) != 0U) {
      kind = "SRANGE";
    }
    ihs::log::debug("[DrmCompositor]   {:<20} id={} value={} [{}]", prop->name,
                    prop->prop_id, value, kind);
    drmModeFreeProperty(prop);
  }
  drmModeFreeObjectProperties(props);
}

const char* PlaneTypeName(const drm::planes::DRMPlaneType t) {
  switch (t) {
    case drm::planes::DRMPlaneType::PRIMARY:
      return "PRIMARY";
    case drm::planes::DRMPlaneType::OVERLAY:
      return "OVERLAY";
    case drm::planes::DRMPlaneType::CURSOR:
      return "CURSOR";
  }
  return "?";
}

}  // namespace

// ─── Lifecycle ───────────────────────────────────────────────────────────

struct DrmCompositor::FrameProfileState {
  FrameProfile p;
};

DrmCompositor::DrmCompositor(DrmBackend* backend,
                             DrmOutputContext out,
                             DrmOtherCard* card)
    : backend_(backend),
      card_(card),
      out_(out),
      profile_(ProfileEnabled() ? std::make_unique<FrameProfileState>()
                                : nullptr) {
  refresh_ns_ = ModeRefreshPeriodNs(out_.mode().clock, out_.mode().htotal,
                                    out_.mode().vtotal);
  repaint_window_base_ns_ = RepaintWindowNsFromEnv(kDefaultRepaintWindowNs);
  repaint_window_adapts_ = RepaintWindowAdaptsFromEnv();
  repaint_window_ns_.store(repaint_window_base_ns_, std::memory_order_relaxed);
  effective_window_ns_.store(repaint_window_base_ns_,
                             std::memory_order_relaxed);
  ihs::log::info(
      "[DrmCompositor] repaint window {} us{}, for frames with a platform view",
      repaint_window_base_ns_ / 1000,
      repaint_window_adapts_ ? ", widened after a missed vblank" : ", fixed");
  // Before the first present, by the only path known yet: the pipeline depth.
  latch_lead_ns_.store(backend_->cfg_.pipeline_depth >= 2
                           ? 0U
                           : static_cast<uint32_t>(std::min<uint64_t>(
                                 repaint_window_base_ns_, UINT32_MAX)),
                       std::memory_order_release);
  // Behind the fence only: without it the raster thread has waited for the GPU
  // by the time it commits.  And unless asked for, only where it is measured to
  // help (FrameQueueGovernor), as it can add a frame of delay.
  const char* env = std::getenv("IVI_DRM_FRAME_QUEUE");
  const std::string_view queue = env != nullptr ? env : "";
  if (queue != "0") {
    queue_enabled_ = out_.resolved().scene_fence;
    queue_auto_ = queue != "1";
    queue_on_ = queue_enabled_ && !queue_auto_;
    ihs::log::info("[DrmCompositor] frame queue {}",
                   !queue_enabled_ ? "off: frames are not fenced here"
                   : queue_auto_   ? "where it helps"
                                   : "on");
  }
  // Last: a flip reader may call either from here on.
  FlipSinks::Add(this);
  FlipSinks::Add(&cursor_flip_sink_);
}

const drm::Device& DrmCompositor::card_device() const {
  return card_ != nullptr ? card_->device() : backend_->device();
}

int DrmCompositor::card_fd() const {
  return card_ != nullptr ? card_->fd() : backend_->drm_fd();
}

std::vector<uint32_t> DrmCompositor::ReservedPlanesOnCard() const {
  if (card_ != nullptr) {
    return card_->ReservedPlanes();
  }
  return backend_->display() != nullptr ? backend_->display()->ReservedPlanes()
                                        : std::vector<uint32_t>{};
}

void DrmCompositor::ReservePlanesOnCard(
    const std::vector<uint32_t>& planes) const {
  if (card_ != nullptr) {
    card_->ReservePlanes(planes);
  } else if (backend_->display() != nullptr) {
    backend_->display()->ReservePlanes(planes);
  }
}

DrmCompositor::~DrmCompositor() {
  WaitForVblankCheck();
  // Before anything else, and unconditionally when the trace is on: the
  // running tally only prints every kFallbackTraceWindow entries, so a session
  // below the window printed nothing at all and zero was indistinguishable
  // from "one short of a window". A final line makes a low count -- which is
  // the interesting answer -- legible without rebuilding for a smaller window.
  if (FallbackTraceEnabled()) {
    LogGlFallbackSites("final");
  }
  // No cursor commit after this, so the wait below covers the last of them.
  // The cursor is the backend's and outlives this: no more kicks from it.
#if HAVE_DRM_CURSOR
  if (cursor_ != nullptr) {
    cursor_->SetMoveListener({});
  }
#endif
  if (cursor_thread_.joinable()) {
    {
      const std::lock_guard<std::mutex> lock(cursor_mu_);
      cursor_stop_ = true;
    }
    cursor_cv_.notify_one();
    cursor_thread_.join();
  }
  StopQueue();
  (void)WaitForPendingFlip();
  // Before anything a handler looks at goes. Waits out one still running: the
  // flag it clears is not the end of it.
  FlipSinks::Remove(&cursor_flip_sink_);
  FlipSinks::Remove(this);
  // The final flip is done, so anything held for its post-flip release is now
  // off the plane -- return it so producers aren't left blocked on a ring slot.
  DrainDeferredScanoutReleases();

  if (texture_blit_fbo_ != 0) {
    glDeleteFramebuffers(1, &texture_blit_fbo_);
  }
  gl_compositor_.reset();

  for (auto& [baton, store] : stores_) {
    DestroyGbmStore(*store);
  }
  for (auto& [baton, store] : stores_) {
    // Copy pointer before deletion so the structured-binding reference
    // (which aliases the map key) does not dangle after the delete.
    const StoreBaton* const ptr = baton;
    delete ptr;
  }
  stores_.clear();

  for (auto& idle : store_pool_) {
    if (idle) {
      DestroyGbmStore(*idle);
    }
  }
  store_pool_.clear();

  for (auto& comp_buf : comp_bufs_) {
    DestroyGbmStore(comp_buf);
  }

  if (bg_store_valid_) {
    DestroyGbmStore(bg_store_);
    bg_store_valid_ = false;
  }
}

// A platform view was GL-composited this present: return the frame this one
// displaced, once the flip that sampled it has completed.
//
// A GL-composited view never reaches a plane, so the scanout retire that fires
// OnScanoutRelease never happens for it. Without this the producer waits out
// its release timeout on every frame -- at 100 ms that is a seventh of the
// display rate, and it reads as the renderer being slow rather than as a missed
// release.
//
// Displaced, not current: the compositor re-samples the bound texture on every
// present until a newer frame arrives, so returning the current one would hand
// the producer a slot still being drawn from. Deferring gives the same "off the
// plane, one present later" guarantee the scanout path has.
//
// Raster thread only, like its three call sites.
void DrmCompositor::NoteGlComposited(
    const std::shared_ptr<ICompositorSurface>& surface,
    const ICompositorSurface::GlLayerTexture& texture) {
  if (!surface) {
    return;
  }
  const uint32_t buffer_id = texture.buffer_id;
  presentation_.Note(surface->GetPresentationSink(), texture.frame,
                     /*zero_copy=*/false);
  const std::scoped_lock rel(deferred_releases_mu_);
  deferred_releases_.push_back(
      {surface, buffer_id, drm::sync::SyncFence{}, /*from_plane=*/false});
}

std::optional<ICompositorSurface::GlLayerTexture>
DrmCompositor::SingleLayerTexture(const ICompositorSurface& surface) {
  if (surface.GetLayerCount() != 1) {
    return std::nullopt;
  }
  return surface.GetLayerGlTexture(0);
}

bool DrmCompositor::IsWholeImage(
    const std::optional<ICompositorSurface::GlLayerTexture>& t,
    const FlutterLayer& layer) {
  // A clipped, rounded, translucent or transformed view is drawn layer by
  // layer: that path crops to the clip, cuts the corners, draws at the opacity
  // and through the view's transform.
  return t && t->name != 0 && t->geometry.IsWhole() && !t->geometry.opaque &&
         !ihs::platform_view::ClipRectOf(layer) &&
         !ihs::platform_view::RoundedClipOf(layer) &&
         !ihs::platform_view::ClipShapesOf(layer) &&
         ihs::platform_view::OpacityOf(layer) >= 1.0f &&
         !ihs::platform_view::IsTransformed(layer);
}

bool DrmCompositor::CompositeLayeredSurface(
    GLuint target_fbo,
    const std::shared_ptr<ICompositorSurface>& surface,
    const FlutterLayer* layer,
    GLint fb_height,
    bool target_top_first,
    bool blend,
    const ICompositorSurface::GlLayerTexture* layer0,
    const DisplayRotation* rotation) {
  // A view under a rotation, skew, mirror or perspective is given in its own
  // pixels, with the map that takes them to the output; its clips are tested
  // against where it really is.
  const std::optional<ihs::platform_view::TransformedView> transformed =
      ihs::platform_view::TransformedViewOf(*layer,
                                            backend_->PresentPixelRatio());
  const RectI view = transformed
                         ? RectI{0, 0, transformed->width, transformed->height}
                         : RectI{static_cast<int32_t>(layer->offset.x),
                                 static_cast<int32_t>(layer->offset.y),
                                 static_cast<int32_t>(layer->size.width),
                                 static_cast<int32_t>(layer->size.height)};
  const std::optional<RectI> clip =
      transformed ? transformed->clip : ihs::platform_view::ClipRectOf(*layer);
  const std::optional<RoundedRect> rounded =
      transformed ? transformed->rounded
                  : ihs::platform_view::RoundedClipOf(*layer);
  // Clips that are not rects on screen, drawn as shapes.
  const std::optional<ClipShapes> shapes =
      ihs::platform_view::ClipShapesOf(*layer);
  return gl_compositor_->CompositeSurfaceLayers(
             target_fbo, *surface, view, fb_height, target_top_first, blend,
             [this, &surface](const ICompositorSurface::GlLayerTexture& t) {
               NoteGlComposited(surface, t);
             },
             layer0, rotation, clip ? &*clip : nullptr,
             ihs::platform_view::OpacityOf(*layer),
             rounded ? &*rounded : nullptr,
             transformed ? &transformed->map : nullptr,
             shapes ? &*shapes : nullptr) > 0;
}

std::optional<DisplayRotation> DrmCompositor::GpuRotation() const {
  const int degrees = out_.rotation();
  if (degrees == 0) {
    return std::nullopt;
  }
  return DisplayRotation{degrees, static_cast<int32_t>(out_.render_width()),
                         static_cast<int32_t>(out_.render_height()),
                         static_cast<int32_t>(out_.width()),
                         static_cast<int32_t>(out_.height())};
}

void DrmCompositor::NoteGlComposited(
    const std::shared_ptr<ICompositorSurface>& surface) {
  if (!surface) {
    return;
  }
  // No zero check. 0 is a valid buffer id -- it is ring slot 0 -- and treating
  // it as "this surface does not track ids" meant slot 0 was never returned to
  // the producer, which waited out its fence on every cycle through the ring.
  // Every timeout in a 100k run was slot 0 and no other.
  //
  // This is only called where a texture is bound, so there is always a real
  // frame to name. A surface that does not override the accessor reports 0 and
  // has no eventfd registered under it, so the release finds nothing and costs
  // nothing.
  const uint32_t bid = surface->GetGlTextureBufferId();
  presentation_.Note(surface->GetPresentationSink(),
                     surface->GetGlTextureFrame(), /*zero_copy=*/false);
  // The frame just sampled, deferred to after this present's flip -- not the
  // frame it displaced.
  //
  // Displacement is not enough, and which way it fails depends on the
  // producer's rate. When it outruns the compositor its frames are superseded
  // before being bound and the supersede path releases them. When it is slower
  // -- the case that matters, because that is when a stall costs something --
  // every frame is consumed instead, so nothing supersedes, and displacement
  // cannot happen until the next submit, which is the thing waiting on the
  // release. A heavy scene deadlocks on its own ring and waits out the timeout
  // every frame.
  //
  // The compositor re-samples a bound texture until a newer one arrives, so
  // this does hand back a buffer that may still be on screen. The ring is what
  // makes that safe: the producer has to cycle every other slot before
  // returning to this one, which is several frames after the flip that read it.
  //
  // Repeat pushes for the same buffer are free -- SignalRelease drops the entry
  // on the first one and a second finds nothing.
  const std::scoped_lock rel(deferred_releases_mu_);
  // No fence: a GL-composited view never reached a commit, so there is no
  // OUT_FENCE to hand back. Its release is the eventfd edge alone.
  deferred_releases_.push_back(
      {surface, bid, drm::sync::SyncFence{}, /*from_plane=*/false});
}

std::vector<DrmCompositor::DeferredScanoutRelease>
DrmCompositor::TakeDeferredScanoutReleases() {
  std::vector<DeferredScanoutRelease> ready;
  const std::scoped_lock lock(deferred_releases_mu_);
  ready.swap(deferred_releases_);
  return ready;
}

void DrmCompositor::FireDeferredScanoutReleases(
    const std::vector<DeferredScanoutRelease>& batch) {
  for (const DeferredScanoutRelease& r : batch) {
    if (!r.surface) {
      continue;
    }
    // Publish the release fence before the eventfd, so a producer woken by the
    // eventfd already has the fence waiting for it rather than racing to read a
    // field that is about to be written.
    //
    // dup, not fd(): SetReleaseFenceFd takes ownership of what it is given,
    // while SyncFence keeps ownership of its own fd and closes it when this
    // batch goes out of scope. Handing over fd() directly would be a double
    // close. Same shape as the Vulkan path's per-view dup.
    //
    // Published unconditionally. HandBackReleaseFence only hands a dup back on
    // a submit that carried an acquire fence, which is exactly the
    // explicit-sync submits, so an implicit producer never sees this and needs
    // no gate here.
    if (r.fence.valid()) {
      const int fd = ::dup(r.fence.fd());
      if (fd < 0) {
        ihs::log::warn(
            "[DrmCompositor] dup(release OUT_FENCE) failed (errno={}); this "
            "buffer releases on the eventfd alone",
            errno);
      } else {
        r.surface->SetReleaseFenceFd(fd);  // takes ownership
      }
    }
    if (r.from_plane) {
      r.surface->OnScanoutKeyRelease(r.key);
    } else {
      r.surface->OnScanoutRelease(
          ICompositorSurface::ScanoutKeyBufferId(r.key));
    }
  }
}

void DrmCompositor::CloseDmabufFds(ICompositorSurface::Dmabuf* db) {
  // Close each distinct fd once. The offer dups every plane, so these are
  // normally all distinct, but the Dmabuf contract permits a single-handle
  // layout to repeat one fd across planes -- closing it twice could reap an
  // unrelated fd that reused the number. Clear every entry holding a value as
  // it is closed.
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

size_t DrmCompositor::PlaneBudget() const {
  // Every plane on the CRTC can take a layer -- the scene puts one small
  // enough on a cursor plane -- except a cursor plane held for the pointer.
  const size_t reserved = cursor_reserved_plane_ != 0 ? 1 : 0;
  return crtc_plane_count_ > reserved ? crtc_plane_count_ - reserved : 0;
}

std::pair<size_t, size_t> DrmCompositor::FramePlaneDemand(
    const FlutterLayer** layers,
    const size_t layer_count) {
  // A plane per backing store and per layer of each platform view. An upper
  // bound: a layer that turns out to be off screen, or not ready, takes none.
  size_t needed = 0;
  size_t shape = layer_count;
  for (size_t i = 0; i < layer_count; ++i) {
    const FlutterLayer* fl = layers[i];
    if (fl == nullptr) {
      continue;
    }
    shape = MixShape(shape, static_cast<uint64_t>(fl->type));
    // Through int64: an offset can be negative, and converting a negative
    // double straight to an unsigned type is undefined.
    const auto bits = [](const double v) {
      return static_cast<uint64_t>(static_cast<int64_t>(v));
    };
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
      const std::lock_guard<std::mutex> lock(surfaces_mu_);
      if (auto it = surfaces_.find(fl->platform_view->identifier);
          it != surfaces_.end()) {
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

void DrmCompositor::RetireScanoutKeys(ICompositorSurface& surface) {
  const std::vector<std::uintptr_t> keys = surface.TakeRetiredScanoutKeys();
  if (keys.empty()) {
    return;
  }
  // A key is cached by whichever of the view's layers showed the buffer, and
  // retiring an unknown key is a no-op, so every layer's pool is told.
  for (void* tag : pv_layer_tags_.TagsOf(&surface)) {
    auto* layer = scene_->find_by_identity_tag(tag);
    auto* pool =
        layer != nullptr
            ? dynamic_cast<drm::scene::ExternalDmaBufPool*>(&layer->source())
            : nullptr;
    if (pool == nullptr) {
      continue;
    }
    for (const std::uintptr_t key : keys) {
      pool->retire(key);
    }
  }
}

bool DrmCompositor::ReleaseDisplacedLocked() {
  displaced_pending_.store(false, std::memory_order_relaxed);
  if (!scene_ || !scene_owns_crtc_ || scene_commit_seq_ == 0 ||
      flip_pending_.load(std::memory_order_acquire)) {
    return false;
  }
  // The last commit's flip has landed: the buffers it displaced are off
  // screen. The scene would hand them back at its next commit, which a
  // producer waiting for one of them never asks for.
  scene_->release_displaced(scene_commit_seq_);
  FireDeferredScanoutReleases(TakeDeferredScanoutReleases());
  return true;
}

void DrmCompositor::AfterSceneUnlock() {
  // A move that came while the scene was held, and that this present did not
  // carry (it skipped its commit, or took the GL fallback).
  if (cursor_ != nullptr) {
    KickCursor();
  }
  if (!displaced_pending_.load(std::memory_order_acquire)) {
    return;
  }
  // Taken by someone else again: they see the flag when they let go.
  const std::unique_lock<std::mutex> lock(scene_mu_, std::try_to_lock);
  if (lock.owns_lock()) {
    (void)ReleaseDisplacedLocked();
  }
}

void DrmCompositor::DrainDeferredScanoutReleases() {
  // Take the batch under the lock, then fire the callbacks without it: they run
  // producer code (an eventfd signal) and must not re-enter under our mutex.
  FireDeferredScanoutReleases(TakeDeferredScanoutReleases());
  std::vector<std::shared_ptr<ICompositorSurface>> fired;
  {
    const std::scoped_lock lock(deferred_releases_mu_);
    fired.swap(fired_on_flip_);
  }
}

void DrmCompositor::ReleaseSceneHold() {
  scene_hold_pending_ = false;
  scene_holds_pv_ = false;
  if (!scene_) {
    return;
  }
  // What this present queued waits for its own flip; set it aside so only the
  // scene's buffers fire now.
  std::vector<DeferredScanoutRelease> queued = TakeDeferredScanoutReleases();

  // A live layer never gives up the buffer it shows; a removed one does. The
  // view's next frame on the plane path starts a fresh pool.
  for (void* tag : scene_pv_tags_) {
    if (auto* layer = scene_->find_by_identity_tag(tag)) {
      scene_->remove_layer(layer->handle());
    }
  }
  scene_pv_tags_.clear();
  pv_layer_tags_.Clear();

  // Rebinding to the same output drains every buffer the scene holds, removed
  // layers' included, and keeps its other layers.
  if (auto r = scene_->rebind(out_.crtc_id(), out_.connector_id(), out_.mode());
      !r) {
    ihs::log::warn(
        "[DrmCompositor] LayerScene::rebind: {}; latching GL fallback for "
        "remaining session",
        r.error().message());
    fallback_latched_ = true;
  }
  scene_rebound_ = true;
  FireDeferredScanoutReleases(TakeDeferredScanoutReleases());

  if (!queued.empty()) {
    const std::scoped_lock lock(deferred_releases_mu_);
    deferred_releases_.insert(deferred_releases_.begin(),
                              std::make_move_iterator(queued.begin()),
                              std::make_move_iterator(queued.end()));
  }
}

// ─── Init helpers ────────────────────────────────────────────────────────

bool DrmCompositor::InitEglExtensions() {
  eglCreateImageKHR_ = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
      eglGetProcAddress("eglCreateImageKHR"));
  eglDestroyImageKHR_ = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
      eglGetProcAddress("eglDestroyImageKHR"));
  glEGLImageTargetTexture2DOES_ =
      reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
          eglGetProcAddress("glEGLImageTargetTexture2DOES"));

  // Native-fence sync — used on direct-scanout for IN_FENCE_FD. Probe
  // for the extension on the active EGLDisplay; eglGetProcAddress can
  // return non-null for extensions the display doesn't actually support.
  eglCreateSyncKHR_ = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
      eglGetProcAddress("eglCreateSyncKHR"));
  eglDestroySyncKHR_ = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
      eglGetProcAddress("eglDestroySyncKHR"));
  eglDupNativeFenceFDANDROID_ =
      reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
          eglGetProcAddress("eglDupNativeFenceFDANDROID"));
  const char* exts = eglQueryString(backend_->egl_display(), EGL_EXTENSIONS);
  const bool has_fence_sync =
      exts && std::strstr(exts, "EGL_KHR_fence_sync") != nullptr;
  const bool has_native_fence =
      exts && std::strstr(exts, "EGL_ANDROID_native_fence_sync") != nullptr;
  has_native_fence_sync_ = has_fence_sync && has_native_fence &&
                           eglCreateSyncKHR_ && eglDestroySyncKHR_ &&
                           eglDupNativeFenceFDANDROID_;
  ihs::log::info(
      "[DrmCompositor] explicit sync via IN_FENCE_FD: {} (fence_sync={}, "
      "native_fence_sync={})",
      has_native_fence_sync_ ? "available" : "unavailable",
      has_fence_sync ? "y" : "n", has_native_fence ? "y" : "n");

  return eglCreateImageKHR_ && eglDestroyImageKHR_ &&
         glEGLImageTargetTexture2DOES_;
}

bool DrmCompositor::EnsurePlaneFormats() {
  if (plane_registry_.has_value()) {
    return true;
  }
  if (!has_crtc()) {
    return false;
  }
  // Enumerating planes needs the DRM device and nothing else -- no GL context,
  // no EGL. InitPlaneAllocator runs from EnsureGlCapsProbed, which is lazy and
  // waits for a current context, so it lands on the first present. A platform
  // view negotiates before that, and a grant has to know what the planes take
  // (#642), so this half is split out and called from both.
  auto reg = drm::planes::PlaneRegistry::enumerate(card_device());
  if (!reg) {
    ihs::log::warn("[DrmCompositor] PlaneRegistry: {}", reg.error().message());
    return false;
  }
  plane_registry_.emplace(std::move(*reg));
  plane_formats_ = PlaneFormats(*plane_registry_, out_.crtc_index(), card_fd());
  scanout_memory_ = ScanoutMemory(card_fd());
  return true;
}

bool DrmCompositor::InitPlaneAllocator() {
  if (!EnsurePlaneFormats()) {
    return false;
  }

  const auto available = plane_registry_->for_crtc(out_.crtc_index());
  crtc_plane_count_ = available.size();
  ihs::log::info(
      "[DrmCompositor] {} planes available for CRTC {} (crtc_index={})",
      available.size(), out_.crtc_id(), out_.crtc_index());
  uint32_t primary_id = 0;
  for (const auto* p : available) {
    auto type_str = "?";
    switch (p->type) {
      case drm::planes::DRMPlaneType::PRIMARY:
        type_str = "PRIMARY";
        break;
      case drm::planes::DRMPlaneType::OVERLAY:
        type_str = "OVERLAY";
        break;
      case drm::planes::DRMPlaneType::CURSOR:
        type_str = "CURSOR";
        break;
    }
    // Per-plane capability detail: one line per plane on a card that can have
    // a dozen, and what an operator needs is the outcome, which is logged at
    // info below ("no plane supports REFLECT_Y ..." / the scene construction).
    ihs::log::debug("[DrmCompositor]   plane {} type={} zpos=[{},{}]", p->id,
                    type_str, p->zpos_min.value_or(-1),
                    p->zpos_max.value_or(-1));
    if (p->type == drm::planes::DRMPlaneType::PRIMARY) {
      // Use zpos_min: when immutable it's the only legal value; when
      // mutable it's still the lowest slot, and we want the root Flutter
      // layer on the bottom.
      primary_zpos_ = p->zpos_min.value_or(0);
      primary_id = static_cast<uint32_t>(p->id);
      // Provisional: whether the primary's rotation enum advertises
      // REFLECT_Y. This is only a hint — vc4/amdgpu DC primaries
      // advertise it but reject it at commit (EINVAL). The non-framed
      // branch below confirms it with a TEST_ONLY commit
      // (ProbePrimaryReflectY) before deciding direct-overlay vs scene.
      primary_supports_reflect_y_ = PlaneSupportsReflectY(*p);
    }
    // Per-plane probe for REFLECT_Y. Direct-scanout in PresentLayers
    // sets rotation=REFLECT_Y so GL-rendered (bottom-up) bits flip to
    // scanout (top-down) order. The drm-cxx allocator's static screen
    // filters planes on a coarse supports_rotation (binary) — it
    // doesn't know whether the rotation property's bitmask actually
    // includes reflect-y. Probing each plane here gives us a
    // CRTC-wide "any plane can satisfy us" verdict, which gates the
    // whole direct-scanout attempt. Without that gate, on hardware
    // where NO plane supports REFLECT_Y, we'd burn a TEST_ONLY per
    // plane per frame before giving up.
    if (PlaneSupportsReflectY(*p)) {
      any_plane_supports_reflect_y_ = true;
      ihs::log::debug("[DrmCompositor]   plane {} supports REFLECT_Y", p->id);
    }
  }
  ihs::log::info("[DrmCompositor] primary plane zpos = {}", primary_zpos_);

  // rockchip VOP2 advertises REFLECT_Y on its planes and even passes a
  // TEST_ONLY atomic commit with it, but an actual reflected scanout
  // faults the display IOMMU into a storm (rk_iommu "stall request timed
  // out" + vop2 POST_BUF_EMPTY), wedging the pipe — a green/black screen.
  // The TEST_ONLY probe can't catch this (it only validates state, not a
  // live scanout), so blocklist the driver: direct-scanout needs
  // REFLECT_Y to flip GL's bottom-up buffer, so with it gone the
  // compositor uses the GL-composite path (Y-flip baked into the shader,
  // scanned un-reflected) which the VOP scans cleanly.
  if (out_.resolved().driver_name == "rockchip") {
    any_plane_supports_reflect_y_ = false;
    ihs::log::info(
        "[DrmCompositor] rockchip: REFLECT_Y scanout faults the VOP IOMMU; "
        "forcing GL composite");
  }

  // Universal diagnostic kill-switch: force GL composite even when
  // REFLECT_Y is available. Useful for bisecting visual artifacts that
  // appear on the direct-scanout path.
  if (const char* v = std::getenv("IVI_DRM_NO_DIRECT_SCANOUT");
      v && *v && *v != '0') {
    any_plane_supports_reflect_y_ = false;
    ihs::log::info(
        "[DrmCompositor] IVI_DRM_NO_DIRECT_SCANOUT set; forcing GL composite");
  }
  ihs::log::info("[DrmCompositor] direct-scanout REFLECT_Y available: {}",
                 any_plane_supports_reflect_y_ ? "yes" : "no");

  // Pre-commit snapshot: what fbcon/prior session left on the pipe.
  // EINVAL on the first atomic TEST usually correlates to a residual
  // property value (cursor bound to CRTC, stale MODE_ID blob, non-default
  // color encoding, etc.) that we don't overwrite. Dumping once at init
  // lets the next failed-TEST diff against a known starting point.
  if (AllocDebug()) {
    const int fd = card_fd();
    DumpObjectProps(fd, out_.crtc_id(), DRM_MODE_OBJECT_CRTC, "CRTC");
    DumpObjectProps(fd, out_.connector_id(), DRM_MODE_OBJECT_CONNECTOR,
                    "Connector");
    for (const auto& p : plane_registry_->all()) {
      char label[32];
      std::snprintf(label, sizeof(label), "Plane[%s]", PlaneTypeName(p.type));
      DumpObjectProps(fd, p.id, DRM_MODE_OBJECT_PLANE, label);
    }
  }

  auto ms = drm::modeset::Modeset::create(card_device(), out_.crtc_id(),
                                          out_.connector_id(), out_.mode());
  if (!ms) {
    ihs::log::error("[DrmCompositor] Modeset::create: {}",
                    ms.error().message());
    return false;
  }
  modeset_.emplace(std::move(*ms));

  allocator_ =
      std::make_unique<drm::planes::Allocator>(card_device(), *plane_registry_);

  // Per-TEST decorator. On the very first atomic commit the CRTC is
  // still inactive; a plane-only TEST fails with EINVAL because you
  // can't bind an FB to an inactive CRTC. Attaching MODE_ID / ACTIVE /
  // connector.CRTC_ID alongside the plane properties lets the kernel
  // validate the full "power up the pipe + program planes" transaction.
  allocator_->set_test_preparer(
      [this](drm::AtomicRequest& r,
             const uint32_t flags) -> drm::expected<void, std::error_code> {
        if ((flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0u && !plane_mode_set_ &&
            modeset_) {
          return modeset_->attach(r);
        }
        return {};
      });

  // Detect framed config (FB smaller than CRTC mode). Allocator won't
  // produce a working commit for this case on drivers that require
  // primary = full CRTC (amdgpu DC); InitFramedMode wires up the
  // dedicated primary-BG + overlay-content path used by PresentFramed.
  framed_ = (out_.width() != out_.mode_width()) ||
            (out_.height() != out_.mode_height());
  if (framed_ && !InitFramedMode()) {
    ihs::log::error(
        "[DrmCompositor] framed-mode init failed; plane path disabled");
    return false;
  }

  // The LayerScene drives the non-framed present path, but it only pays
  // off where the bottom-up GL backing store can reach scanout — i.e.
  // some plane supports REFLECT_Y. On hardware where NO plane does
  // (amdgpu DC: primary + overlays all advertise ROTATE_0 only), the
  // scene would set REFLECT_Y on every candidate plane, fail every
  // atomic TEST with EINVAL, and fall back to a slow CompositeCanvas
  // read-back. Skip scene construction entirely there: scene_ stays
  // null and PresentLayers falls through to the legacy GL-composite
  // path (which gates direct-scanout on any_plane_supports_reflect_y_
  // and composites with the orientation flip otherwise). Framed mode
  // keeps its own manual primary-BG + overlay layout.
  if (!framed_ && any_plane_supports_reflect_y_) {
    // Confirm the primary's advertised REFLECT_Y with a TEST_ONLY commit
    // (the enum bitmask false-positives on vc4). If the primary can't
    // actually take REFLECT_Y but an overlay can, use zero-copy
    // direct-overlay mode (opaque BG on the primary, BS on a REFLECT_Y
    // overlay); otherwise drive the scene (direct-scan on the primary).
    primary_supports_reflect_y_ =
        ProbePrimaryReflectY(primary_id, primary_supports_reflect_y_);
    if (!primary_supports_reflect_y_ && InitDirectOverlay()) {
      direct_overlay_mode_ = true;
      // Skip LayerScene construction; PresentDirectOverlay drives the
      // atomic commit manually and never touches scene_.
    } else {
      drm::scene::LayerScene::Config scene_cfg{};
      scene_cfg.crtc_id = out_.crtc_id();
      scene_cfg.connector_id = out_.connector_id();
      scene_cfg.mode = out_.mode();
      scene_cfg.plane_registry = &*plane_registry_;
      auto scene = drm::scene::LayerScene::create(
          const_cast<drm::Device&>(card_device()), scene_cfg);
      if (!scene) {
        ihs::log::error("[DrmCompositor] LayerScene::create: {}",
                        scene.error().message());
        return false;
      }
      scene_ = std::move(*scene);
      ApplyCursorReservation();
      InstallCursorHook();
      ihs::log::info(
          "[DrmCompositor] LayerScene constructed (crtc={} connector={})",
          scene_cfg.crtc_id, scene_cfg.connector_id);
    }
  } else if (!framed_) {
    ihs::log::info(
        "[DrmCompositor] no plane supports REFLECT_Y; using GL-composite "
        "path (scene direct-scanout needs the flip)");
  }

  return true;
}

bool DrmCompositor::InitFramedMode() {
  // Pick the primary plane (already selected by the allocator's zpos
  // lookup) and the first overlay plane whose zpos range straddles
  // primary_zpos_ + 1 and that advertises the composition buffer's
  // scanout format. The overlay scans out the framed content; the
  // primary scans out a mode-sized opaque BG for the remainder of the
  // CRTC so amdgpu DC's "primary must cover CRTC" check is satisfied.
  // The registry is filled on the first present. An extent change before
  // one -- a resize asked for at startup (#953) -- gets here without it.
  if (!EnsurePlaneFormats()) {
    return false;
  }
  const uint32_t comp_format = out_.resolved().primary_format;
  const uint64_t want_overlay_zpos = primary_zpos_ + 1;

  // Overlay planes on a card can be valid for several CRTCs, so a co-tenant
  // view may already own the first one. Skip planes the device-context reports
  // reserved so two views on one card don't collide on a shared overlay.
  const std::vector<uint32_t> reserved = ReservedPlanesOnCard();
  const auto is_reserved = [&reserved](uint32_t id) {
    return std::find(reserved.begin(), reserved.end(), id) != reserved.end();
  };

  for (const auto* p : plane_registry_->for_crtc(out_.crtc_index())) {
    if (p->type == drm::planes::DRMPlaneType::PRIMARY &&
        framed_primary_id_ == 0) {
      framed_primary_id_ = p->id;
      continue;
    }
    if (p->type == drm::planes::DRMPlaneType::OVERLAY &&
        (framed_overlay_id_ == 0 || !framed_direct_)) {
      if (!p->supports_format(comp_format) || is_reserved(p->id)) {
        continue;
      }
      // Rather one that can show Flutter's own buffer.
      const bool direct = any_plane_supports_reflect_y_ &&
                          p->supports_format(out_.resolved().bs_format) &&
                          PlaneSupportsReflectY(*p);
      if (framed_overlay_id_ != 0 && !direct) {
        continue;
      }
      framed_direct_ = direct;
      // Clamp to the advertised zpos range. When the overlay zpos is
      // immutable (rare), we have to take whatever it reports — the
      // allocator-free commit will still succeed as long as primary
      // and overlay don't land on the same zpos on the same CRTC.
      uint64_t zpos = want_overlay_zpos;
      if (p->zpos_min.has_value() && zpos < *p->zpos_min) {
        zpos = *p->zpos_min;
      }
      if (p->zpos_max.has_value() && zpos > *p->zpos_max) {
        zpos = *p->zpos_max;
      }
      framed_overlay_id_ = p->id;
      framed_overlay_zpos_ = zpos;
    }
  }
  if (framed_primary_id_ == 0 || framed_overlay_id_ == 0) {
    ihs::log::error(
        "[DrmCompositor] framed mode needs 1 primary + 1 overlay plane on "
        "CRTC {} (primary={}, overlay={})",
        out_.crtc_id(), framed_primary_id_, framed_overlay_id_);
    return false;
  }

  // Claim these planes so the next view on this card excludes them.
  ReservePlanesOnCard({framed_primary_id_, framed_overlay_id_});

  // Cache property IDs for both planes so PresentFramed can build the
  // atomic request without repeated kernel round-trips.
  const int fd = card_fd();
  if (auto r = framed_props_.cache_properties(fd, framed_primary_id_,
                                              DRM_MODE_OBJECT_PLANE);
      !r) {
    ihs::log::error("[DrmCompositor] cache primary props: {}",
                    r.error().message());
    return false;
  }
  if (auto r = framed_props_.cache_properties(fd, framed_overlay_id_,
                                              DRM_MODE_OBJECT_PLANE);
      !r) {
    ihs::log::error("[DrmCompositor] cache overlay props: {}",
                    r.error().message());
    return false;
  }
  // Also, cache non-cursor planes we'll need to disable each frame, so
  // their FB_ID/CRTC_ID IDs are resolvable without touching the kernel.
  for (const auto* p : plane_registry_->for_crtc(out_.crtc_index())) {
    if (p->type == drm::planes::DRMPlaneType::CURSOR) {
      continue;
    }
    if (p->id == framed_primary_id_ || p->id == framed_overlay_id_) {
      continue;
    }
    (void)framed_props_.cache_properties(fd, p->id, DRM_MODE_OBJECT_PLANE);
  }

  ihs::log::info(
      "[DrmCompositor] framed mode: primary={} overlay={} (zpos={}), "
      "BG {}x{}, content {}x{} at ({},{}), Flutter's buffer {}",
      framed_primary_id_, framed_overlay_id_, framed_overlay_zpos_,
      out_.mode_width(), out_.mode_height(), out_.width(), out_.height(),
      (out_.mode_width() - out_.width()) / 2,
      (out_.mode_height() - out_.height()) / 2,
      framed_direct_ ? "on the plane" : "composited");
  return true;
}

bool DrmCompositor::InitCompositionBuffers() {
  // Composition buffer scans out on the primary plane, so its GBM format
  // must match what the primary accepts — use the resolved format, not a
  // hardcoded constant. (XRGB on most drivers, XBGR on e.g. tilcdc.)
  const uint32_t format = out_.resolved().primary_format;
  // The scene and direct-overlay paths scan Flutter's own buffers out. They
  // may never need these two, so the first frame that does makes them.
  if (!framed_ && (scene_ || direct_overlay_mode_)) {
    return true;
  }
  if (!framed_direct_ && !EnsureCompositionBuffers()) {
    return false;
  }

  if (framed_) {
    // Mode-sized opaque BG pinned to the primary plane for the session.
    // Filled with black once via GL; contents never change — the overlay
    // plane carries all moving pixels. Created here (after comp_bufs_)
    // so the same GL context used for composition is current.
    if (!CreateGbmStore(bg_store_, out_.mode_width(), out_.mode_height(),
                        format) ||
        !EnsureDrmFbId(bg_store_)) {
      ihs::log::error("[DrmCompositor] BG GBM store create failed");
      return false;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, bg_store_.fbo);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();  // commit BG pixels before the first atomic scanout binds it
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    bg_store_valid_ = true;
  }
  return true;
}

void DrmCompositor::EnsureGlCapsProbed() {
  if (gl_caps_probed_) {
    return;
  }
  gl_caps_.Probe();
  gl_compositor_ = std::make_unique<GlCompositor>(&gl_caps_);

  // Only Impeller needs it, as on wayland-egl (SamplesFor). Its OpenGL ES
  // backend anti-aliases geometry only through MSAA, and it binds the FBO of
  // a backing store the embedder hands it as is (render_pass_gles.cc), so a
  // single-sample store gets none, with GL_EXT_multisampled_render_to_texture
  // or without. Skia anti-aliases on its own, and it wraps the store as
  // single-sample, so reading back from a multisampled one (dst reads,
  // backdrop filters) would fail. MSAA also needs a blit to resolve it and a
  // packed depth/stencil, both ES3 core. Off unless msaa_samples is set, and
  // then under Impeller the log says so, since every edge will be aliased.
  const std::optional<uint32_t>& setting = backend_->cfg_.msaa_samples;
  const uint32_t requested = setting.value_or(0);
  const bool impeller = ihs::engine_switches::ImpellerActive();
  const uint32_t samples =
      EglFboBackingStore::SamplesFor(requested, gl_caps_, impeller);
  const char* why_off = nullptr;
  if (!impeller) {
    why_off = "Skia";
  } else if (!setting.has_value()) {
    why_off = "not set; Impeller will not anti-alias, see --msaa-samples";
  } else if (requested <= 1) {
    why_off = "msaa_samples <= 1";
  } else if (!gl_caps_.has_blit_framebuffer ||
             !gl_caps_.has_packed_depth_stencil || samples <= 1) {
    why_off = "no multisample renderbuffers";
  }
  msaa_samples_ = why_off == nullptr ? static_cast<GLsizei>(samples) : 0;
  if (msaa_samples_ > 1) {
    const auto* ext = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    if (ext != nullptr &&
        std::string_view(ext).find("GL_EXT_multisampled_render_to_texture") !=
            std::string_view::npos) {
      framebuffer_texture_multisample_ =
          reinterpret_cast<FramebufferTextureMultisampleFn>(
              eglGetProcAddress("glFramebufferTexture2DMultisampleEXT"));
      renderbuffer_storage_multisample_ext_ =
          reinterpret_cast<RenderbufferStorageMultisampleFn>(
              eglGetProcAddress("glRenderbufferStorageMultisampleEXT"));
      if (renderbuffer_storage_multisample_ext_ == nullptr) {
        framebuffer_texture_multisample_ = nullptr;
      }
    }
    ihs::log::info("[DrmCompositor] backing-store MSAA: {}x", msaa_samples_);
  } else {
    ihs::log::info("[DrmCompositor] backing-store MSAA: off ({})", why_off);
  }
  if (!InitEglExtensions()) {
    ihs::log::error("[DrmCompositor] missing EGL_KHR_image / GL_OES_EGL_image");
  }

  // A GPU-rotated display never takes the plane path. No plane is asked to
  // rotate: the composite turns the picture, so it works on a display whose
  // planes have no rotation property at all. Direct scanout of a backing
  // store would show it unturned.
  //
  // Otherwise, only take the plane path if DriverProbe said this driver
  // supports it (atomic + primary + ≥1 overlay). Otherwise, all frames go
  // through PresentViaGlFallback — same outcome as before, just honest about
  // it.
  if (const auto rot = GpuRotation(); rot.has_value()) {
    ihs::log::info(
        "[DrmCompositor] rotation {}: GL composite turns {}x{} onto the {}x{} "
        "panel; plane path off",
        rot->degrees, rot->render_w, rot->render_h, rot->panel_w, rot->panel_h);
  } else if (!has_crtc()) {
    // Between a card given up and taken again: frames are drawn, not shown.
    ihs::log::debug("[DrmCompositor] view {} has no CRTC; no plane path",
                    clock_view_id_);
  } else if (out_.resolved().use_plane_compositor) {
    if (!InitPlaneAllocator()) {
      ihs::log::warn(
          "[DrmCompositor] plane allocator init failed; GL fallback");
    } else {
      // Flip planes_available_ BEFORE InitCompositionBuffers so the
      // CreateGbmStore call-chain inside it imports each comp BO as a
      // KMS FB. Otherwise, comp.drm_fb_id is 0, and the atomic commit
      // tells the kernel to disable the primary plane — blank screen.
      planes_available_ = true;
      if (InitCompositionBuffers()) {
        ihs::log::info("[DrmCompositor] plane allocator active");
      } else {
        planes_available_ = false;
        ihs::log::warn(
            "[DrmCompositor] composition buffer init failed; GL fallback");
      }
    }
  } else {
    ihs::log::info(
        "[DrmCompositor] plane compositor disabled by probe; GL path");
  }

  // pipeline_depth is read only by DrmBackend::Present(), which runs only
  // when the plane path is not driving scanout. Asking for depth 2 here is
  // not an error, but it does nothing until the plane path falls back, and
  // IVI_DRM_PRESENT_TRACE stays empty for the same reason. Say so once
  // rather than leave the flag and its own diagnostic both looking broken.
  if (planes_available_ && backend_->cfg_.pipeline_depth >= 2) {
    ihs::log::warn(
        "[DrmCompositor] --drm-pipeline-depth={} does not apply while the "
        "plane path owns scanout; it takes effect only if the plane path "
        "falls back to GL composite",
        backend_->cfg_.pipeline_depth);
  }

  gl_caps_probed_ = true;
}

// ─── GBM store create / destroy ──────────────────────────────────────────

bool DrmCompositor::CreateStoreSlot(GbmBackingStore& store,
                                    const size_t i,
                                    const bool force_scanout) const {
  const uint32_t w = store.width;
  const uint32_t h = store.height;
  const uint32_t format = store.format;
  uint32_t usage = (planes_available_ || force_scanout)
                       ? (GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT)
                       : GBM_BO_USE_RENDERING;
  // On another card (#1004) the buffer is drawn here and scanned out there:
  // LINEAR is the layout two devices agree on without asking each other.
  if (card_ != nullptr) {
    usage |= GBM_BO_USE_LINEAR;
  }

  auto& slot = store.pool[i];
  static std::atomic<uint64_t> next_id{1};
  slot.id = next_id.fetch_add(1, std::memory_order_relaxed);
  slot.bo = gbm_bo_create(backend_->gbm(), w, h, format, usage);
  if (!slot.bo) {
    ihs::log::error("[DrmCompositor] gbm_bo_create slot={} {}x{}: {}", i, w, h,
                    std::strerror(errno));
    return false;
  }

  // Import the gbm_bo via EGL_EXT_image_dma_buf_import. Mesa's
  // EGL_NATIVE_PIXMAP_KHR-over-gbm_bo convention is not implemented
  // by NVIDIA's EGL (returns EGL_BAD_PARAMETER on L4T). The dmabuf
  // path is portable across amdgpu / Intel / Mali / NVIDIA. Modifier
  // attribs are appended when the bo carries a real modifier —
  // required by NVIDIA, harmless to Mesa.
  const int dmabuf_fd = gbm_bo_get_fd(slot.bo);
  if (dmabuf_fd < 0) {
    ihs::log::error("[DrmCompositor] gbm_bo_get_fd slot={}: {}", i,
                    std::strerror(errno));
    return false;
  }
  const uint32_t stride = gbm_bo_get_stride_for_plane(slot.bo, 0);
  const uint32_t offset = gbm_bo_get_offset(slot.bo, 0);
  const uint64_t modifier = gbm_bo_get_modifier(slot.bo);

  // eglCreateImageKHR's attrib_list is EGLint*, not EGLAttrib*;
  // modifier halves are passed as the bit-pattern of each 32-bit half.
  std::array<EGLint, 21> attribs{};
  size_t n = 0;
  attribs[n++] = EGL_WIDTH;
  attribs[n++] = static_cast<EGLint>(w);
  attribs[n++] = EGL_HEIGHT;
  attribs[n++] = static_cast<EGLint>(h);
  attribs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
  attribs[n++] = static_cast<EGLint>(format);
  attribs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;
  attribs[n++] = dmabuf_fd;
  attribs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
  attribs[n++] = static_cast<EGLint>(offset);
  attribs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
  attribs[n++] = static_cast<EGLint>(stride);
  if (modifier != DRM_FORMAT_MOD_INVALID) {
    attribs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
    attribs[n++] = static_cast<EGLint>(modifier & 0xffffffffULL);
    attribs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
    attribs[n++] = static_cast<EGLint>(modifier >> 32);
  }
  attribs[n++] = EGL_NONE;

  slot.egl_image = eglCreateImageKHR_(
      backend_->egl_display(), EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
      static_cast<EGLClientBuffer>(nullptr), attribs.data());
  close(dmabuf_fd);  // EGL dup's the fd; safe to close after the call.
  if (slot.egl_image == EGL_NO_IMAGE_KHR) {
    ihs::log::error(
        "[DrmCompositor] eglCreateImageKHR(slot={}, LINUX_DMA_BUF, "
        "fourcc={}, stride={}, offset={}, mod=0x{:x}): 0x{:x}",
        i, drm::format_name(format), stride, offset, modifier, eglGetError());
    return false;
  }

  if (!pv_modifier_logged_) {
    pv_modifier_logged_ = true;
    ihs::log::info(
        "[DrmCompositor] platform-view import: fourcc={} mod=0x{:016x} ({})",
        drm::format_name(format), modifier,
        modifier == DRM_FORMAT_MOD_INVALID  ? "invalid"
        : modifier == DRM_FORMAT_MOD_LINEAR ? "linear"
                                            : "tiled or compressed");
  }
  glGenTextures(1, &slot.color_tex);
  glBindTexture(GL_TEXTURE_2D, slot.color_tex);
  glEGLImageTargetTexture2DOES_(GL_TEXTURE_2D,
                                static_cast<GLeglImageOES>(slot.egl_image));
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  return true;
}

bool DrmCompositor::CreateGbmStore(GbmBackingStore& store,
                                   uint32_t w,
                                   uint32_t h,
                                   const uint32_t format,
                                   const size_t pool_size,
                                   const bool force_scanout) const {
  if (pool_size == 0 || pool_size > GbmBackingStore::kMaxPoolSize) {
    ihs::log::error(
        "[DrmCompositor] CreateGbmStore: pool_size={} out of range [1, {}]",
        pool_size, GbmBackingStore::kMaxPoolSize);
    return false;
  }
  store.width = w;
  store.height = h;
  store.format = format;
  store.pool_size = pool_size;
  // Allocate N (= pool_size) gbm_bos + EGLImages + color textures, one
  // per pool slot. Shared FBO + depth/stencil RB are created once at the
  // end and attached to slot 0 initially; PresentLayers rebinds the
  // color attachment as the pool rotates. On any per-slot failure,
  // DestroyGbmStore handles partial state (it tolerates zero-value
  // fields in each slot).
  for (size_t i = 0; i < pool_size; ++i) {
    if (!CreateStoreSlot(store, i, force_scanout)) {
      DestroyGbmStore(store);
      return false;
    }
  }

  // Shared FBO + depth/stencil RB. Color attachment initially points
  // at slot 0; PresentLayers rebinds it as the pool rotates.
  store.active_idx = 0;
  store.pool[0].state = GbmBackingStore::Slot::State::Active;

  glGenFramebuffers(1, &store.fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, store.fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                         store.pool[0].color_tex, 0);

  AttachDepthStencil(store);

  if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
    ihs::log::error("[DrmCompositor] FBO incomplete");
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    DestroyGbmStore(store);
    return false;
  }
  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  // KMS framebuffer import is deferred to EnsureDrmFbId(). Callers that
  // immediately scan out this BO (comp_bufs_, bg_store_) must invoke
  // EnsureDrmFbId() after construction; Flutter-side backing stores
  // let the layer-setup path import on the first direct-scanout use.
  return true;
}

void DrmCompositor::AttachDepthStencil(GbmBackingStore& store) const {
  const auto w = static_cast<GLsizei>(store.width);
  const auto h = static_cast<GLsizei>(store.height);
  glGenRenderbuffers(1, &store.depth_stencil_rb);
  glBindRenderbuffer(GL_RENDERBUFFER, store.depth_stencil_rb);
  if (gl_caps_.has_packed_depth_stencil) {
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8_OES, w, h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                              GL_RENDERBUFFER, store.depth_stencil_rb);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                              GL_RENDERBUFFER, store.depth_stencil_rb);
  } else {
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, w, h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                              GL_RENDERBUFFER, store.depth_stencil_rb);
  }
  glBindRenderbuffer(GL_RENDERBUFFER, 0);
}

bool DrmCompositor::EnsureDrmFbId(GbmBackingStore& store) const {
  auto& slot = store.active();
  if (slot.drm_fb_id != 0) {
    return true;
  }
  if (!slot.bo) {
    return false;
  }
  slot.drm_fb_id = ImportBoAsFb(slot.bo);
  return slot.drm_fb_id != 0;
}

uint32_t DrmCompositor::ImportBoAsFb(gbm_bo* bo) const {
  const uint32_t w = gbm_bo_get_width(bo);
  const uint32_t h = gbm_bo_get_height(bo);
  const uint32_t format = gbm_bo_get_format(bo);
  const uint64_t modifier = gbm_bo_get_modifier(bo);
  const int plane_count = gbm_bo_get_plane_count(bo);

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
  // The bo's handles are the render card's. On another card (#1004) it is
  // imported there through its dma-buf -- one for the whole bo, which every
  // plane's offset is into (gbm_bo_get_fd_for_plane is newer than Debian
  // bullseye's GBM). The framebuffer keeps the buffer alive, so the handle is
  // closed once it is made: DRM_IOCTL_GEM_CLOSE, as drmCloseBufferHandle is
  // newer than bullseye's libdrm.
  uint32_t imported = 0;
  const auto close_imported = [&imported, this] {
    if (imported != 0) {
      drm_gem_close req{};
      req.handle = imported;
      (void)drmIoctl(card_fd(), DRM_IOCTL_GEM_CLOSE, &req);
    }
  };
  if (card_ != nullptr) {
    const int dmabuf = gbm_bo_get_fd(bo);
    const int rc =
        dmabuf < 0 ? -1 : drmPrimeFDToHandle(card_fd(), dmabuf, &imported);
    const int import_errno = errno;
    if (dmabuf >= 0) {
      close(dmabuf);
    }
    if (rc != 0) {
      ihs::log::error(
          "[DrmCompositor] {} cannot import a {}x{} {} buffer from the render "
          "card: {}",
          card_->path(), w, h, drm::format_name(format),
          std::strerror(dmabuf < 0 ? EBADF : import_errno));
      imported = 0;
      return 0;
    }
    for (int i = 0; i < plane_count && i < 4; ++i) {
      handles[i] = imported;
    }
  }

  uint32_t fb_id = 0;
  const bool use_modifiers = (modifier != DRM_FORMAT_MOD_INVALID) &&
                             (modifier != DRM_FORMAT_MOD_LINEAR);

  if (use_modifiers) {
    if (drmModeAddFB2WithModifiers(card_fd(), w, h, format, handles, pitches,
                                   offsets, modifiers, &fb_id,
                                   DRM_MODE_FB_MODIFIERS) != 0) {
      ihs::log::error(
          "[DrmCompositor] drmModeAddFB2WithModifiers({}x{}, fmt=0x{:08x}, "
          "mod=0x{:016x}, planes={}): {}",
          w, h, format, modifier, plane_count, std::strerror(errno));
      close_imported();
      return 0;
    }
    if (backend_->cfg_.debug_backend) {
      ihs::log::debug(
          "[DrmCompositor] AddFB2WithModifiers fb_id={} {}x{} fmt=0x{:08x} "
          "mod=0x{:016x} planes={}",
          fb_id, w, h, format, modifier, plane_count);
    }
  } else {
    if (drmModeAddFB2(card_fd(), w, h, format, handles, pitches, offsets,
                      &fb_id, 0) != 0) {
      ihs::log::error(
          "[DrmCompositor] drmModeAddFB2({}x{}, fmt=0x{:08x}, linear): {}", w,
          h, format, std::strerror(errno));
      close_imported();
      return 0;
    }
    if (backend_->cfg_.debug_backend) {
      ihs::log::debug(
          "[DrmCompositor] AddFB2 fb_id={} {}x{} fmt=0x{:08x} linear", fb_id, w,
          h, format);
    }
  }
  close_imported();
  return fb_id;
}

bool DrmCompositor::AttachMsaaInPlace(GbmBackingStore& store) const {
  while (glGetError() != GL_NO_ERROR) {
  }
  glGenRenderbuffers(1, &store.msaa_depth_stencil_rb);
  glBindRenderbuffer(GL_RENDERBUFFER, store.msaa_depth_stencil_rb);
  renderbuffer_storage_multisample_ext_(
      GL_RENDERBUFFER, msaa_samples_, GL_DEPTH24_STENCIL8_OES,
      static_cast<GLsizei>(store.width), static_cast<GLsizei>(store.height));
  glBindRenderbuffer(GL_RENDERBUFFER, 0);

  glGenFramebuffers(1, &store.msaa_fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, store.msaa_fbo);
  framebuffer_texture_multisample_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                   GL_TEXTURE_2D, store.active().color_tex, 0,
                                   msaa_samples_);
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                            GL_RENDERBUFFER, store.msaa_depth_stencil_rb);
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                            GL_RENDERBUFFER, store.msaa_depth_stencil_rb);
  const bool ok =
      glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
      glGetError() == GL_NO_ERROR;
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  store.msaa_in_place = ok;
  if (!ok) {
    ReleaseMsaaTarget(store);
  }
  return ok;
}

bool DrmCompositor::CreateMsaaTarget(GbmBackingStore& store) {
  if (msaa_in_place_ && AttachMsaaInPlace(store)) {
    ReleaseDepthStencil(store);
    return true;
  }
  const auto w = static_cast<GLsizei>(store.width);
  const auto h = static_cast<GLsizei>(store.height);
  // A multisample resolve needs the same color format on both sides. An
  // EGLImage texture takes GL_RGBA8 from a fourcc with alpha and GL_RGB8
  // from one without; the trial resolve below catches any other mismatch.
  const bool alpha = store.format == GBM_FORMAT_ARGB8888 ||
                     store.format == GBM_FORMAT_ABGR8888;
  const GLenum color_format = alpha ? GL_RGBA8_OES : GL_RGB8_OES;

  glGenRenderbuffers(1, &store.msaa_color_rb);
  glBindRenderbuffer(GL_RENDERBUFFER, store.msaa_color_rb);
  gl_caps_.renderbuffer_storage_multisample(GL_RENDERBUFFER, msaa_samples_,
                                            color_format, w, h);
  glGenRenderbuffers(1, &store.msaa_depth_stencil_rb);
  glBindRenderbuffer(GL_RENDERBUFFER, store.msaa_depth_stencil_rb);
  gl_caps_.renderbuffer_storage_multisample(GL_RENDERBUFFER, msaa_samples_,
                                            GL_DEPTH24_STENCIL8_OES, w, h);
  glBindRenderbuffer(GL_RENDERBUFFER, 0);

  glGenFramebuffers(1, &store.msaa_fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, store.msaa_fbo);
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                            GL_RENDERBUFFER, store.msaa_color_rb);
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                            GL_RENDERBUFFER, store.msaa_depth_stencil_rb);
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                            GL_RENDERBUFFER, store.msaa_depth_stencil_rb);
  const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  // One trial resolve. A resolve that fails leaves the scanout buffer
  // unwritten on every frame, so fall back to single-sample instead.
  bool ok = status == GL_FRAMEBUFFER_COMPLETE;
  if (ok) {
    for (int i = 0; i < 8 && glGetError() != GL_NO_ERROR; ++i) {
    }
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(kReadFramebuffer, store.msaa_fbo);
    glBindFramebuffer(kDrawFramebuffer, store.fbo);
    gl_caps_.blit_framebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT,
                              GL_NEAREST);
    const GLenum err = glGetError();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    ok = err == GL_NO_ERROR;
    // Some drivers resolve into no scanout buffer, whatever the format, but
    // draw multisampled into one.
    if (!ok && framebuffer_texture_multisample_ != nullptr) {
      ReleaseMsaaTarget(store);
      if (AttachMsaaInPlace(store)) {
        ihs::log::info(
            "[DrmCompositor] MSAA drawn straight into the scanout buffer: the "
            "driver resolves into none (0x{:x})",
            err);
        msaa_in_place_ = true;
        ReleaseDepthStencil(store);
        return true;
      }
    }
    if (!ok) {
      ihs::log::warn(
          "[DrmCompositor] MSAA resolve into {} failed (0x{:x}); backing "
          "store stays single-sample",
          drm::format_name(store.format), err);
    }
  } else {
    ihs::log::warn(
        "[DrmCompositor] MSAA framebuffer incomplete (0x{:x}); backing store "
        "stays single-sample",
        status);
  }
  if (!ok) {
    ReleaseMsaaTarget(store);
    return false;
  }

  ReleaseDepthStencil(store);
  return true;
}

void DrmCompositor::ReleaseDepthStencil(GbmBackingStore& store) {
  // Flutter no longer renders into store.fbo; at most it is the resolve target.
  glBindFramebuffer(GL_FRAMEBUFFER, store.fbo);
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                            GL_RENDERBUFFER, 0);
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT,
                            GL_RENDERBUFFER, 0);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glDeleteRenderbuffers(1, &store.depth_stencil_rb);
  store.depth_stencil_rb = 0;
}

void DrmCompositor::ResolveMsaaStores(const FlutterLayer** layers,
                                      const size_t layer_count) const {
  // Color, depth and stencil: the depth/stencil Flutter renders with is
  // never read after the frame either.
  static constexpr std::array<GLenum, 3> kAttachments = {
      GL_COLOR_ATTACHMENT0, GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT};
  bool resolved = false;
  for (size_t i = 0; i < layer_count; ++i) {
    const FlutterLayer* fl = layers[i];
    if (fl == nullptr || fl->type != kFlutterLayerContentTypeBackingStore ||
        fl->backing_store == nullptr) {
      continue;
    }
    const auto* baton = static_cast<StoreBaton*>(fl->backing_store->user_data);
    if (baton == nullptr || baton->store == nullptr ||
        baton->store->msaa_fbo == 0) {
      continue;
    }
    const GbmBackingStore& store = *baton->store;
    const auto w = static_cast<GLint>(store.width);
    const auto h = static_cast<GLint>(store.height);
    if (store.msaa_in_place) {
      // Nothing to copy; the depth/stencil need not be written back.
      if (gl_caps_.invalidate_framebuffer != nullptr) {
        glBindFramebuffer(GL_FRAMEBUFFER, store.msaa_fbo);
        gl_caps_.invalidate_framebuffer(GL_FRAMEBUFFER, 2, &kAttachments[1]);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
      }
      continue;
    }
    if (!resolved) {
      // The blit is clipped by the scissor test, which Flutter leaves set.
      glDisable(GL_SCISSOR_TEST);
      resolved = true;
    }
    glBindFramebuffer(kReadFramebuffer, store.msaa_fbo);
    glBindFramebuffer(kDrawFramebuffer, store.fbo);
    gl_caps_.blit_framebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT,
                              GL_NEAREST);
    if (gl_caps_.invalidate_framebuffer != nullptr) {
      gl_caps_.invalidate_framebuffer(kReadFramebuffer,
                                      static_cast<GLsizei>(kAttachments.size()),
                                      kAttachments.data());
    }
  }
  if (resolved) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }
}

void DrmCompositor::ReleaseIdleMsaaTargets() {
  // avoid_backing_store_cache has Flutter collect every store after each
  // present and take it back from the pool for the next frame, so a store
  // still pooled when a frame presents was not used by that frame: an overlay
  // whose platform view went away, or a size no longer drawn. Its MSAA target
  // is the bulk of its memory (about 66 MB at 1080p and 4x);
  // CreateBackingStore builds it again if the store is taken back.
  for (const auto& idle : store_pool_) {
    if (idle && idle->msaa_fbo != 0) {
      ReleaseMsaaTarget(*idle);
      idle->msaa_released = true;
    }
  }
}

void DrmCompositor::ReleaseMsaaTarget(GbmBackingStore& store) {
  if (store.msaa_fbo != 0) {
    glDeleteFramebuffers(1, &store.msaa_fbo);
    store.msaa_fbo = 0;
  }
  if (store.msaa_color_rb != 0) {
    glDeleteRenderbuffers(1, &store.msaa_color_rb);
    store.msaa_color_rb = 0;
  }
  if (store.msaa_depth_stencil_rb != 0) {
    glDeleteRenderbuffers(1, &store.msaa_depth_stencil_rb);
    store.msaa_depth_stencil_rb = 0;
  }
  store.msaa_in_place = false;
}

void DrmCompositor::DestroyGbmStore(GbmBackingStore& store) const {
  // Shared resources first: one FBO + one depth/stencil RB per BS.
  ReleaseMsaaTarget(store);
  if (store.fbo != 0) {
    glDeleteFramebuffers(1, &store.fbo);
    store.fbo = 0;
  }
  if (store.depth_stencil_rb != 0) {
    glDeleteRenderbuffers(1, &store.depth_stencil_rb);
    store.depth_stencil_rb = 0;
  }
  for (auto& slot : store.pool) {
    DestroyStoreSlot(slot);
  }
  store.active_idx = 0;
}

void DrmCompositor::DestroyStoreSlot(GbmBackingStore::Slot& slot) const {
  if (slot.color_tex != 0) {
    glDeleteTextures(1, &slot.color_tex);
  }
  if (slot.egl_image != EGL_NO_IMAGE_KHR && eglDestroyImageKHR_) {
    eglDestroyImageKHR_(backend_->egl_display(), slot.egl_image);
  }
  if (slot.drm_fb_id != 0) {
    drmModeRmFB(card_fd(), slot.drm_fb_id);
  }
  if (slot.bo) {
    gbm_bo_destroy(slot.bo);
  }
  slot = {};
}

// ─── Page-flip synchronization ───────────────────────────────────────────

void DrmCompositor::OnFlipEvent(const unsigned int sequence,
                                const unsigned int tv_sec,
                                const unsigned int tv_usec) {
  // Every release queued so far is off screen now: the scene hands back a
  // buffer only once the flip after the one that displaced it has completed,
  // and a GL-composited frame's was queued by the present this flip shows.
  // Taken before OnFlipComplete clears flip_pending_, so the next present,
  // still waiting on that flag, has queued nothing yet.
  //
  // These used to wait for the top of the next present. A producer whose ring
  // was out of buffers then submitted nothing, so nothing asked for that
  // present, and it waited for good.
  std::vector<DeferredScanoutRelease> off_screen =
      TakeDeferredScanoutReleases();
  AdaptRepaintWindow(FlipTime(sequence, tv_sec, tv_usec).ust_ns);
  // Before the flag clears: a present waiting on it reads the vblank next.
  last_flip_ns_.store(FlipTime(sequence, tv_sec, tv_usec).ust_ns,
                      std::memory_order_release);
  ivi::ViewFrameClocks::Instance().Publish(
      clock_view_id_, FlipTime(sequence, tv_sec, tv_usec).ust_ns, refresh_ns_);
  OnFlipComplete();
  FireDeferredScanoutReleases(off_screen);
  // And what the scene still holds of the frames this flip took off screen.
  // Never waits: a present holding the scene sees the flag when it lets go.
  if (scene_) {
    displaced_pending_.store(true, std::memory_order_release);
    AfterSceneUnlock();
    // A present holding the scene through its repaint window takes them.
    WakeFlipWaiters();
  }
  if (!off_screen.empty()) {
    const std::scoped_lock lock(deferred_releases_mu_);
    for (auto& r : off_screen) {
      fired_on_flip_.push_back(std::move(r.surface));
    }
  }
  presentation_.Presented(atomic_serial_.load(std::memory_order_acquire),
                          FlipTime(sequence, tv_sec, tv_usec));
  // Only the vsync-driving (primary) output returns the baton; additional
  // outputs present off the same engine tick and must not double-deliver.
  if (drives_vsync_) {
    backend_->DeliverVsyncFromFlip(tv_sec, tv_usec);
  }
  // A move during the flip waited for it.
  if (cursor_ != nullptr) {
    KickCursor();
  }
}

void DrmCompositor::OnLegacyFlipPresented(const uint64_t serial,
                                          const unsigned int sequence,
                                          const unsigned int tv_sec,
                                          const unsigned int tv_usec) {
  const PresentationTime shown = FlipTime(sequence, tv_sec, tv_usec);
  AdaptRepaintWindow(shown.ust_ns);
  last_flip_ns_.store(shown.ust_ns, std::memory_order_release);
  ivi::ViewFrameClocks::Instance().Publish(clock_view_id_, shown.ust_ns,
                                           refresh_ns_);
  presentation_.Presented(serial, shown);
}

PresentationTime DrmCompositor::FlipTime(const unsigned int sequence,
                                         const unsigned int tv_sec,
                                         const unsigned int tv_usec) const {
  // A flip event's time is the kernel's vblank timestamp on CLOCK_MONOTONIC,
  // and it arrives because the display completed the flip, at a vblank.
  PresentationTime t;
  t.ust_ns = static_cast<uint64_t>(tv_sec) * 1'000'000'000ULL +
             static_cast<uint64_t>(tv_usec) * 1000ULL;
  t.refresh_ns = refresh_ns_;
  t.msc = sequence;
  t.flags = kPresentedVsync | kPresentedHwClock | kPresentedHwCompletion;
  return t;
}

PresentationTime DrmCompositor::NowTime() const {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  PresentationTime t;
  t.ust_ns = static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
             static_cast<uint64_t>(ts.tv_nsec);
  t.refresh_ns = refresh_ns_;
  return t;
}

uint64_t DrmCompositor::StagePresentation() {
  const uint64_t serial = atomic_serial_.load(std::memory_order_relaxed) + 1;
  presentation_.Commit(serial);
  // Both stores happen before the ioctl. OnFlipEvent reads atomic_serial_ to
  // name the serial a flip showed, and a NONBLOCK commit's event can be
  // dispatched before the ioctl returns -- so publishing afterwards means that
  // event reports serial-1. Worse than one wrong report: every later flip then
  // reports the frame before the one it showed, because each commit adds one
  // serial and each event consumes one, so the offset never closes.
  atomic_serial_.store(serial, std::memory_order_release);
  return serial;
}

void DrmCompositor::SettlePresentation(const uint64_t serial,
                                       const bool blocking) {
  // Every atomic path reaches here once its commit succeeded; the GL fallback
  // counts inside DrmBackend::Present. One counter across both, so a session
  // that latches the fallback mid-way still reads as one series. The series
  // is the primary output's; a secondary's frames would double it.
  if (drives_vsync_) {
    backend_->LogPresentedFrame();
  }
  last_frame_commit_ns_.store(NowTime().ust_ns, std::memory_order_release);
  if (blocking) {
    // A blocking commit has taken effect when it returns and sends no event.
    presentation_.Presented(serial, NowTime());
  }
}

void DrmCompositor::WithdrawPresentation(const uint64_t serial) {
  // Order mirrors ScopedFlipArm::Abort: unpublish first, then give the notes
  // back. A flip event racing in between reads serial-1, which is correct --
  // that is the frame on screen.
  atomic_serial_.store(serial - 1, std::memory_order_release);
  presentation_.Withdraw(serial);
}

void DrmCompositor::OnFlipComplete() {
  // Called from DrmBackend::UnifiedPageFlipHandler on the platform
  // task runner thread when planes are active. Baton return is the
  // unified handler's job; we just record the flip.
  // Advance the BS-slot release pipeline. The slots that *were*
  // scanning out are now displaced and free; the slots from the most
  // recent commit (front of in_flight_slots_) become the new scanning
  // set. The event we just received is semantically "previous front
  // retired, new front is now active", which is exactly this
  // transition.
  {
    std::lock_guard<std::mutex> lock(slot_pipeline_mu_);
    for (auto& ref : scanning_slots_) {
      ref.store->pool[ref.slot_idx].state = GbmBackingStore::Slot::State::Free;
    }
    scanning_slots_.clear();
    if (!in_flight_slots_.empty()) {
      scanning_slots_ = std::move(in_flight_slots_.front());
      in_flight_slots_.pop_front();
    }
  }

  // After the slots: a present waiting for this picks one at once, and would
  // find none free.
  flip_fenced_.store(false, std::memory_order_release);
  flip_pending_.store(false, std::memory_order_release);
  WakeFlipWaiters();

  // The backend's flip stats and stall detector track the primary output.
  if (drives_vsync_) {
    backend_->RecordFlipComplete();
  }
}

size_t DrmCompositor::ChooseRenderSlotLocked(GbmBackingStore& store) {
  // Start at the next index so a healthy pool still cycles round-robin; the
  // gate only changes which slot is picked when the obvious one is not free.
  const size_t next = (store.active_idx + 1) % store.pool_size;
  for (size_t i = 0; i < store.pool_size; ++i) {
    const size_t idx = (next + i) % store.pool_size;
    if (store.pool[idx].state == GbmBackingStore::Slot::State::Free) {
      return idx;
    }
  }
  // Nothing free: the frame outran its own flip event, so no slot has been
  // released yet. Fall back to plain round-robin, which is what this did
  // before the gate existed -- at pool_size 3 a slot is ~2 vblanks old by the
  // time the cycle returns to it. Warn once; a steady stream of these means
  // the pool is too small for the cadence, not that a frame was lost.
  ++slot_gate_misses_;
  if (!warned_slot_gate_) {
    warned_slot_gate_ = true;
    ihs::log::warn(
        "[DrmCompositor] no free backing-store slot (pool_size={}); reusing "
        "slot {} round-robin. Further occurrences counted, not logged.",
        store.pool_size, next);
  }
  return next;
}

std::vector<DrmCompositor::SlotRef> DrmCompositor::ActiveSlotsOf(
    const std::vector<GbmBackingStore*>& stores) {
  std::vector<SlotRef> slots;
  slots.reserve(stores.size());
  for (GbmBackingStore* store : stores) {
    if (store == nullptr || store->pool_size <= 1) {
      continue;
    }
    slots.push_back({store, store->active_idx});
  }
  return slots;
}

DrmCompositor::ScopedSlotPublish::ScopedSlotPublish(DrmCompositor& owner,
                                                    std::vector<SlotRef> slots,
                                                    const bool nonblocking)
    : owner_(owner),
      slots_(std::move(slots)),
      live_(nonblocking && !slots_.empty()) {
  if (!live_) {
    return;
  }
  std::lock_guard<std::mutex> lock(owner_.slot_pipeline_mu_);
  for (const auto& ref : slots_) {
    ref.store->pool[ref.slot_idx].state = GbmBackingStore::Slot::State::Pending;
  }
  owner_.in_flight_slots_.push_back(slots_);
}

DrmCompositor::ScopedSlotPublish::~ScopedSlotPublish() {
  Abort();
}

void DrmCompositor::ScopedSlotPublish::Abort() noexcept {
  if (!live_) {
    return;
  }
  live_ = false;
  std::lock_guard<std::mutex> lock(owner_.slot_pipeline_mu_);
  // The generation is normally still queued, but an event for an *earlier*
  // commit can have promoted it to scanning in the meantime. Nothing will ever
  // scan these out, so clear it from wherever it landed rather than assuming
  // the back of the deque.
  const auto same = [this](const std::vector<SlotRef>& gen) {
    return gen.size() == slots_.size() &&
           std::equal(gen.begin(), gen.end(), slots_.begin(),
                      [](const SlotRef& a, const SlotRef& b) {
                        return a.store == b.store && a.slot_idx == b.slot_idx;
                      });
  };
  for (auto it = owner_.in_flight_slots_.begin();
       it != owner_.in_flight_slots_.end(); ++it) {
    if (same(*it)) {
      owner_.in_flight_slots_.erase(it);
      break;
    }
  }
  if (same(owner_.scanning_slots_)) {
    owner_.scanning_slots_.clear();
  }
  // Back to Active: the FBO still points here and Flutter may render into it
  // again, because no rotation followed a commit that did not happen.
  for (const auto& ref : slots_) {
    ref.store->pool[ref.slot_idx].state = GbmBackingStore::Slot::State::Active;
  }
}

void DrmCompositor::ChooseNextSlots(const std::vector<GbmBackingStore*>& stores,
                                    std::vector<PendingRotation>& rotations) {
  // One critical section for the whole frame: Slot::state is written here and
  // by OnFlipComplete, so the choice has to be atomic with respect to it. The
  // GL rebinds it implies are done by ApplyRotations once the lock is dropped.
  std::lock_guard<std::mutex> lock(slot_pipeline_mu_);
  for (GbmBackingStore* store : stores) {
    if (store == nullptr || store->pool_size <= 1) {
      continue;
    }
    const size_t next_idx = ChooseRenderSlotLocked(*store);
    store->active_idx = next_idx;
    store->pool[next_idx].state = GbmBackingStore::Slot::State::Active;
    ++slot_rotations_;
    rotations.push_back({store, next_idx});
  }
}
bool DrmCompositor::ApplyRotations(
    const std::vector<PendingRotation>& rotations) {
  for (const auto& r : rotations) {
    // Rebind the FBO's color attachment to the new slot's texture. The FBO ID
    // handed to Flutter is unchanged; only the attachment moves, so Flutter's
    // cached FBO state stays valid.
    glBindFramebuffer(GL_FRAMEBUFFER, r.store->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           r.store->pool[r.next_idx].color_tex, 0);
    if (r.store->msaa_in_place) {
      glBindFramebuffer(GL_FRAMEBUFFER, r.store->msaa_fbo);
      framebuffer_texture_multisample_(
          GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
          r.store->pool[r.next_idx].color_tex, 0, msaa_samples_);
      glBindFramebuffer(GL_FRAMEBUFFER, r.store->fbo);
    }
    if (backend_->cfg_.debug_backend) {
      GLint attached_tex = 0;
      glGetFramebufferAttachmentParameteriv(
          GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &attached_tex);
      if (static_cast<GLuint>(attached_tex) !=
          r.store->pool[r.next_idx].color_tex) {
        ihs::log::warn(
            "[DrmCompositor] FBO rebind verify failed: expected "
            "color_tex={} got={}",
            r.store->pool[r.next_idx].color_tex, attached_tex);
      }
    }
  }
  return !rotations.empty();
}

bool DrmCompositor::WaitForPendingFlip() const {
  // The card's flip reader (owned by DrmDisplay, on its own thread) is the
  // single reader of the shared fd: it drains PAGE_FLIP_EVENTs and clears
  // flip_pending_ via UnifiedPageFlipHandler → OnFlipComplete. We only wait for
  // the flag -- we must NOT read the fd here (a second reader would race the
  // reader thread). Waiting on the flag is also what makes a merged
  // raster+platform thread safe: an independent thread delivers the completion,
  // so blocking here can never deadlock the thread that must drain it.
  using namespace std::chrono_literals;
  // Bounded wait: on nvidia-drm a flip event can be lost; without a cap the
  // destructor's wait spins forever and the process never exits on SIGTERM. A
  // healthy 60Hz flip clears in ~16ms so the cap never fires in normal
  // operation.
  constexpr auto kFlipWaitTimeout = 100ms;
  const auto start = std::chrono::steady_clock::now();
  const FlipWaitBudget budget(start);
  auto deadline = start + kFlipWaitTimeout;
  while (flip_pending_.load(std::memory_order_acquire)) {
    // Session went inactive between submitting the flip and the kernel firing
    // PAGE_FLIP_EVENT — the event will never come. OnResume() clears
    // flip_pending_; bail now so the rasterizer doesn't spin forever.
    if (paused_.load(std::memory_order_acquire)) {
      return false;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      // A flip waits for the frame's in-fence first, and then for the vblank
      // after it.  The event is late only once the GPU has been done for the
      // whole timeout, however long the frame took: a commit before that would
      // return EBUSY and lose the frame.
      const auto left = FlipGraceLeft(kFlipWaitTimeout);
      const auto result =
          budget.Extend(std::chrono::steady_clock::now(), left, deadline);
      if (result == FlipWaitBudget::Result::kWait) {
        continue;
      }
      if (result == FlipWaitBudget::Result::kStalled) {
        if (paused_.load(std::memory_order_acquire)) {
          return false;
        }
        if (!flip_pending_.load(std::memory_order_acquire)) {
          return true;
        }
        // Teardown also waits here. Never retire a stalled scanout buffer.
        shutdown_guard::ExitOnFlipStall();
      }
      ihs::log::warn(
          "[DrmCompositor] WaitForPendingFlip: no flip completion after "
          "100ms; proceeding (PAGE_FLIP_EVENT likely lost)");
      return true;
    }
    // Woken by the flip.  The slice bounds the wait where the flag is cleared
    // without a wake: a commit that failed on another thread disarms it.
    std::unique_lock<std::mutex> lock(flip_wake_mu_);
    flip_wake_cv_.wait_until(
        lock, std::min(deadline, std::chrono::steady_clock::now() + 5ms),
        [this] {
          return !flip_pending_.load(std::memory_order_acquire) ||
                 paused_.load(std::memory_order_acquire);
        });
  }
  return true;
}

void DrmCompositor::WakeFlipWaiters() const {
  // Taken so that a waiter is either before its check or asleep.
  {
    const std::lock_guard<std::mutex> lock(flip_wake_mu_);
  }
  flip_wake_cv_.notify_all();
}

drm::sync::SyncFence DrmCompositor::CreateRenderFence() const {
  if (!has_native_fence_sync_) {
    return {};
  }
  EGLDisplay display = backend_->egl_display();
  glFlush();  // the fence covers what is queued before it
  EGLSyncKHR sync =
      eglCreateSyncKHR_(display, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
  if (sync == EGL_NO_SYNC_KHR) {
    return {};
  }
  glFlush();  // the fence has an fd only once it is flushed itself
  const int fd = eglDupNativeFenceFDANDROID_(display, sync);
  eglDestroySyncKHR_(display, sync);
  if (fd == EGL_NO_NATIVE_FENCE_FD_ANDROID) {
    return {};
  }
  auto fence = drm::sync::SyncFence::import_fd(fd);  // dups
  ::close(fd);
  return fence ? std::move(*fence) : drm::sync::SyncFence{};
}

bool DrmCompositor::FenceSceneFrame(
    const std::vector<GbmBackingStore*>& stores) {
  drm::sync::SyncFence frame = CreateRenderFence();
  if (!frame.valid()) {
    return false;
  }
  for (GbmBackingStore* store : stores) {
    if (store == nullptr) {
      continue;
    }
    auto fence = drm::sync::SyncFence::import_fd(frame.fd());
    if (!fence) {
      for (GbmBackingStore* s : stores) {
        if (s != nullptr) {
          s->acquire_fence = {};
        }
      }
      return false;
    }
    store->acquire_fence = std::move(*fence);
  }
  const std::lock_guard<std::mutex> lock(scene_fence_mu_);
  scene_fence_ = std::move(frame);
  ++scene_frames_fenced_;
  return true;
}

std::chrono::nanoseconds DrmCompositor::FlipGraceLeft(
    const std::chrono::nanoseconds timeout) const {
  const std::lock_guard<std::mutex> lock(scene_fence_mu_);
  if (!scene_fence_.valid()) {
    return std::chrono::nanoseconds::zero();
  }
  return ::FlipGraceLeft(scene_fence_.fd(), NsNow(), timeout);
}

bool DrmCompositor::SceneFencePending() const {
  const std::lock_guard<std::mutex> lock(scene_fence_mu_);
  if (!scene_fence_.valid()) {
    return false;
  }
  pollfd pfd{scene_fence_.fd(), POLLIN, 0};
  return ::poll(&pfd, 1, 0) == 0;
}

bool DrmCompositor::PlainFrame::Matches(const PlainFrame& now) const {
  return valid && now.valid && offset.x == now.offset.x &&
         offset.y == now.offset.y && size.width == now.size.width &&
         size.height == now.size.height && width == now.width &&
         height == now.height && format == now.format &&
         modifier == now.modifier;
}

DrmCompositor::PlainFrame DrmCompositor::PlainFrameOf(
    const FlutterLayer& layer,
    const GbmBackingStore& store) {
  return {true,
          layer.offset,
          layer.size,
          store.width,
          store.height,
          store.format,
          gbm_bo_get_modifier(store.active().bo)};
}

bool DrmCompositor::TryQueueFrame(const FlutterLayer** layers,
                                  const size_t layer_count) {
  // Nothing in flight: a commit now is as good, and carries the frame a thread
  // hop sooner.
  if (!queue_on_ || !plain_.valid ||
      !flip_pending_.load(std::memory_order_acquire) ||
      queue_refused_.exchange(false, std::memory_order_acq_rel)) {
    return false;
  }
  if (layer_count != 1 || layers[0] == nullptr ||
      layers[0]->type != kFlutterLayerContentTypeBackingStore ||
      layers[0]->backing_store == nullptr) {
    return false;
  }
  if (!plane_mode_set_ || !scene_owns_crtc_ || scene_rebound_ || scene_stale_) {
    return false;
  }
  auto* baton = static_cast<StoreBaton*>(layers[0]->backing_store->user_data);
  GbmBackingStore* store = baton != nullptr ? baton->store : nullptr;
  if (store == nullptr || !EnsureDrmFbId(*store) ||
      !plain_.Matches(PlainFrameOf(*layers[0], *store))) {
    return false;
  }
  bool grow = false;
  {
    // Flutter draws its next frame into this store while the slot it just
    // drew waits, so another has to be free now.
    const std::lock_guard<std::mutex> lock(slot_pipeline_mu_);
    bool free_slot = false;
    for (size_t i = 0; i < store->pool_size; ++i) {
      free_slot |= i != store->active_idx &&
                   store->pool[i].state == GbmBackingStore::Slot::State::Free;
    }
    // The other three are on screen, behind the flip and about to be queued.
    if (!free_slot && store->pool_size >= kFlutterBsQueuePoolSize) {
      return false;
    }
    grow = !free_slot;
  }
  if (grow && !GrowForQueue(*store)) {
    return false;
  }
  drm::sync::SyncFence fence = CreateRenderFence();
  if (!fence.valid()) {
    return false;
  }
  QueuedFrame frame{store, store->active_idx, std::move(fence)};
  std::vector<PendingRotation> rotations;
  ChooseNextSlots({store}, rotations);
  if (ApplyRotations(rotations)) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }
  {
    const std::lock_guard<std::mutex> lock(queue_mu_);
    queued_.emplace(std::move(frame));
    queue_active_.store(true, std::memory_order_release);
    if (!queue_thread_.joinable()) {
      queue_thread_ = std::thread([this] { QueueLoop(); });
    }
  }
  queue_cv_.notify_all();
  // Not timed: it did not wait for a repaint window.
  composite_start_ns_ = 0;
  return true;
}

bool DrmCompositor::GrowForQueue(GbmBackingStore& store) {
  const size_t added = store.pool_size;
  if (!CreateStoreSlot(store, added)) {
    ihs::log::warn(
        "[DrmCompositor] frame queue off: no memory for another buffer");
    queue_enabled_ = false;
    queue_on_ = false;
    return false;
  }
  // The flip thread looks at the slots of a store.
  const std::lock_guard<std::mutex> lock(slot_pipeline_mu_);
  store.pool_size = added + 1;
  return true;
}

void DrmCompositor::ShrinkAfterQueue() {
  // While the queue is being judged it may be back within a second.
  if (!queue_auto_ || queue_on_ || !governor_.off()) {
    return;
  }
  const auto shrink = [this](GbmBackingStore* store) {
    if (store == nullptr || store->pool_size <= kFlutterBsPoolSize) {
      return;
    }
    GbmBackingStore::Slot slot;
    {
      const std::lock_guard<std::mutex> lock(slot_pipeline_mu_);
      const size_t last = store->pool_size - 1;
      // Free: neither drawn into, on its way to the screen nor on it.
      if (last == store->active_idx ||
          store->pool[last].state != GbmBackingStore::Slot::State::Free) {
        return;  // a later present finds it so
      }
      slot = std::exchange(store->pool[last], {});
      store->pool_size = last;
    }
    DestroyStoreSlot(slot);
  };
  for (const auto& [baton, store] : stores_) {
    shrink(store.get());
  }
  for (const auto& store : store_pool_) {
    shrink(store.get());
  }
}

void DrmCompositor::GovernQueue(const FlutterLayer** layers,
                                const size_t layer_count) {
  // Flutter keeps the pace of the output that drives it, no other.
  if (!queue_enabled_ || !queue_auto_ || !drives_vsync_) {
    return;
  }
  const bool plain = layer_count == 1 && layers[0] != nullptr &&
                     layers[0]->type == kFlutterLayerContentTypeBackingStore &&
                     plane_mode_set_;
  governor_.SetPeriodNs(refresh_ns_);
  const bool on = governor_.OnPresent(
      NsNow(), plain, flip_pending_.load(std::memory_order_acquire));
  if (on == queue_on_) {
    return;
  }
  queue_on_ = on;
  if (!on) {
    draw_start_ns_ = 0;
    last_draw_slow_ = false;
    quick_queued_ = 0;
    // Flutter is a frame ahead, and at the display's rate would stay there.
    backend_->SkipNextVblank();
  }
  ihs::log::debug("[DrmCompositor] frame queue {}",
                  !on                  ? "off"
                  : governor_.trying() ? "on, to see if it helps"
                                       : "on: more frames with it");
}

void DrmCompositor::DrainQueueWhenQuick(const bool queued) {
  if (!queue_on_ || !drives_vsync_) {
    return;
  }
  if (last_draw_slow_) {
    quick_queued_limit_ = kQuickQueuedMin;
  }
  if (!queued || last_draw_ns_ > backend_->RefreshPeriodNs() / 2) {
    quick_queued_ = 0;
    return;
  }
  // A slow frame put Flutter a frame ahead, and at the display's own rate it
  // never falls back: the frames only wait longer to be shown.
  if (++quick_queued_ < quick_queued_limit_) {
    return;
  }
  quick_queued_ = 0;
  quick_queued_limit_ = std::min(quick_queued_limit_ * 2, kQuickQueuedMax);
  backend_->SkipNextVblank();
}

void DrmCompositor::WaitForQueue() {
  std::unique_lock<std::mutex> lock(queue_mu_);
  queue_cv_.wait(lock, [this] { return !queued_ && !queue_busy_; });
}

void DrmCompositor::StopQueue() {
  WaitForQueue();
  {
    const std::lock_guard<std::mutex> lock(queue_mu_);
    queue_stop_ = true;
  }
  queue_cv_.notify_all();
  if (queue_thread_.joinable()) {
    queue_thread_.join();
  }
}

void DrmCompositor::QueueLoop() {
  pthread_setname_np(pthread_self(), "drm-queue");
  std::unique_lock<std::mutex> lock(queue_mu_);
  while (true) {
    queue_cv_.wait(lock, [this] { return queued_ || queue_stop_; });
    if (!queued_) {
      return;
    }
    QueuedFrame frame = std::move(*queued_);
    queued_.reset();
    queue_busy_ = true;
    lock.unlock();
    CommitQueued(std::move(frame));
    lock.lock();
    queue_busy_ = false;
    queue_active_.store(false, std::memory_order_release);
    queue_cv_.notify_all();
  }
}

void DrmCompositor::CommitQueued(QueuedFrame frame) {
  bool refused = false;
  bool shown = false;
  for (bool done = false; !done;) {
    const bool waited = WaitForPendingFlip();
    {
      const std::lock_guard<std::mutex> lock(scene_mu_);
      // Paused, or the output went away: the resume draws a new frame.
      if (!waited || paused_.load(std::memory_order_acquire) ||
          unplugged_.load(std::memory_order_acquire) ||
          backend_->LeaseRevoked() || fallback_latched_ || scene_ == nullptr ||
          !plane_mode_set_) {
        done = true;
      } else if (!flip_pending_.load(std::memory_order_acquire)) {
        shown = CommitQueuedLocked(frame);
        refused = !shown;
        done = true;
      }
      // Otherwise a cursor move was committed since the wait: wait for that.
    }
  }
  if (!shown) {
    const std::lock_guard<std::mutex> lock(slot_pipeline_mu_);
    frame.store->pool[frame.slot].state = GbmBackingStore::Slot::State::Free;
  }
  AfterSceneUnlock();
  if (refused) {
    // It may have been the last frame of an animation.  Ask for another, which
    // is presented in full, with the fallbacks that has.
    queue_refused_.store(true, std::memory_order_release);
    if (auto* engine =
            backend_->engine_handle_.load(std::memory_order_acquire)) {
      (void)backend_->ScheduleFrameOnPlatform(engine);
    }
  }
}

bool DrmCompositor::CommitQueuedLocked(QueuedFrame& frame) {
#if defined(UNIT_TEST)
  if (refuse_queued_for_test_.exchange(false)) {
    return false;
  }
#endif
  if (scene_->find_by_identity_tag(&lone_baton_) == nullptr) {
    return false;
  }
  DrainDeferredScanoutReleases();
  if (displaced_pending_.load(std::memory_order_acquire)) {
    (void)ReleaseDisplacedLocked();
  }
  auto fence = drm::sync::SyncFence::import_fd(frame.fence.fd());
  if (!fence) {
    ihs::log::warn("[DrmCompositor] queued frame's fence: {}",
                   fence.error().message());
    return false;
  }
  frame.store->acquire_fence = std::move(*fence);
  {
    const std::lock_guard<std::mutex> lock(scene_fence_mu_);
    scene_fence_ = std::move(frame.fence);
    ++scene_frames_fenced_;
  }
  lone_source_->Retarget(frame.store);
  frame.store->scanout_idx = frame.slot;
  ScopedSlotPublish slots(*this, {{frame.store, frame.slot}},
                          /*nonblocking=*/true);
  ScopedFlipArm arm(flip_pending_, backend_->vsync_, /*nonblocking=*/true,
                    drives_vsync_, /*mirror_source_pending=*/false);
  flip_fenced_.store(true, std::memory_order_release);
  ScopedPresentation pres(*this, /*blocking=*/false);
  const auto report =
      scene_->commit(DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK,
                     static_cast<IFlipSink*>(this));
  frame.store->scanout_idx.reset();
  if (!report) {
    ihs::log::warn(
        "[DrmCompositor] queued frame: {}; presenting the next in full",
        report.error().message());
    frame.store->acquire_fence = {};
    return false;
  }
  slots.Commit();
  pres.Commit();
  arm.Commit();
  scene_commit_seq_ = report->commit_seq;
  frames_queued_.fetch_add(1, std::memory_order_acq_rel);
  // Landed already: its handler could not take the scene.
  if (!flip_pending_.load(std::memory_order_acquire)) {
    DrainDeferredScanoutReleases();
    (void)ReleaseDisplacedLocked();
  }
  return true;
}

void DrmCompositor::RetireSceneFence() {
  drm::sync::SyncFence fence;
  {
    const std::lock_guard<std::mutex> lock(scene_fence_mu_);
    fence = std::exchange(scene_fence_, {});
  }
  const uint64_t start = std::exchange(fenced_start_ns_, 0);
  const DrawTime drawn = std::exchange(committed_, {});
  if (!fence.valid()) {
    return;
  }
  const uint64_t done = SyncFileSignaledNs(fence.fd());
  // The queue catches up by itself (DrainQueueWhenQuick).
  if (!queue_on_ && drawn.start_ns != 0 &&
      catch_up_.OnFrame(
          drawn.behind,
          done != 0 ? std::max(done, drawn.end_ns) - drawn.start_ns : 0,
          backend_->RefreshPeriodNs())) {
    backend_->SkipNextVblank();
    caught_up_.fetch_add(1, std::memory_order_acq_rel);
  }
  if (start == 0) {
    return;
  }
  composite_ns_ = TrackCompositeNs(
      composite_ns_,
      std::max(fenced_cpu_ns_, done > start ? done - start : uint64_t{0}));
}

void DrmCompositor::CatchUpPageFlip() {
  const PageFlipDraw drawn = std::exchange(page_flip_, {});
  if (drawn.scene.start_ns == 0) {
    return;
  }
  const uint64_t drawn_ns =
      drawn.scene_fence.valid() && drawn.composite_fence.valid()
          ? DrawnAroundWaitNs(drawn.scene.start_ns, drawn.scene.end_ns,
                              SyncFileSignaledNs(drawn.scene_fence.fd()),
                              drawn.waited_ns,
                              SyncFileSignaledNs(drawn.composite_fence.fd()))
          : 0;
  if (catch_up_.OnFrame(drawn.scene.behind, drawn_ns,
                        backend_->RefreshPeriodNs())) {
    backend_->SkipNextVblank();
    caught_up_.fetch_add(1, std::memory_order_acq_rel);
  }
}

void DrmCompositor::PublishLatchLead() {
  const bool waits = !((fallback_latched_ || !planes_available_) &&
                       backend_->cfg_.pipeline_depth >= 2);
  latch_lead_ns_.store(
      waits ? static_cast<uint32_t>(std::min<uint64_t>(
                  effective_window_ns_.load(std::memory_order_relaxed),
                  UINT32_MAX))
            : 0U,
      std::memory_order_release);
}

void DrmCompositor::TrackComposite() {
  if (composite_start_ns_ == 0) {
    return;
  }
  // CPU time to the commit: the GL work the present did, and any wait on it.
  // GPU work still running behind an in-fence is not in it, so a fenced scene
  // frame is counted once its fence has signaled (RetireSceneFence).
  if (scene_frame_fenced_) {
    fenced_start_ns_ = std::exchange(composite_start_ns_, 0);
    fenced_cpu_ns_ = NsNow() - fenced_start_ns_;
    return;
  }
  composite_ns_ =
      TrackCompositeNs(composite_ns_, NsNow() - composite_start_ns_);
  composite_start_ns_ = 0;
}

void DrmCompositor::AdaptRepaintWindow(const uint64_t shown_ns) {
  const FlipVerdict verdict =
      JudgeFlip(commit_target_ns_.exchange(0), shown_ns, refresh_ns_);
  if (verdict == FlipVerdict::kUnjudged || !repaint_window_adapts_) {
    return;
  }
  const uint64_t was = repaint_window_ns_.load(std::memory_order_relaxed);
  const uint64_t now =
      AdaptRepaintWindowNs(was, repaint_window_base_ns_, refresh_ns_,
                           verdict == FlipVerdict::kMissed);
  repaint_window_ns_.store(now, std::memory_order_relaxed);
  // Each widening (a miss; at most a few before the cap) and the return to
  // the base, not every step of the easing back.
  if (now > was) {
    ihs::log::info(
        "[DrmCompositor] repaint window widened to {} us after a missed "
        "vblank",
        now / 1000);
  } else if (now != was && now == repaint_window_base_ns_) {
    ihs::log::info("[DrmCompositor] repaint window back to {} us", now / 1000);
  }
}

bool DrmCompositor::LatchesPlatformViews(const FlutterLayer** layers,
                                         const size_t count) {
  for (size_t i = 0; i < count; ++i) {
    if (layers[i] != nullptr &&
        layers[i]->type == kFlutterLayerContentTypePlatformView) {
      return true;
    }
  }
  return false;
}

void DrmCompositor::WaitForRepaintWindow(const bool latches,
                                         const bool scene_held) {
  if (!latches) {
    // Commit at once: the flip still lands on the next vblank, and the
    // raster thread is free for the next frame sooner. Not judged, as a
    // wider window would not have helped it.
    window_target_ns_ = 0;
    composite_start_ns_ = 0;
    last_hold_ns_ = 0;
    return;
  }
  const uint64_t arrival = NsNow();
  const uint64_t last_flip = last_flip_ns_.load(std::memory_order_acquire);
  // Never less than the composite and the commit after it take, or every
  // flip misses; and 0, at once, when even the widest window cannot fit
  // them. The miss-driven window alone stops 0.2 ms above its 5 ms base at
  // 144 Hz (#995).
  const uint64_t window = EffectiveRepaintWindowNs(
      repaint_window_ns_.load(std::memory_order_relaxed), composite_ns_,
      refresh_ns_);
  effective_window_ns_.store(window, std::memory_order_relaxed);
  const uint64_t delay =
      RepaintDelayNs(arrival, last_flip, refresh_ns_, window);
  last_hold_ns_ = delay;
  if (delay > 0 && !scene_held) {
    std::this_thread::sleep_for(std::chrono::nanoseconds(delay));
  } else if (delay > 0) {
    // The previous frame's flip usually lands during this hold. Its handler
    // cannot take the scene, which this present has, so the buffers it took
    // off screen are handed back here rather than when the hold ends.
    const auto until =
        std::chrono::steady_clock::now() + std::chrono::nanoseconds(delay);
    for (;;) {
      {
        std::unique_lock<std::mutex> lk(flip_wake_mu_);
        flip_wake_cv_.wait_until(lk, until, [this]() {
          return displaced_pending_.load(std::memory_order_acquire);
        });
      }
      if (!displaced_pending_.load(std::memory_order_acquire)) {
        break;  // the window is open
      }
      (void)ReleaseDisplacedLocked();  // clears the flag
    }
  }
  composite_start_ns_ = NsNow();
  // Every present path latches and commits straight after this: the vblank it
  // is judged against, so a composite that overruns it counts as a miss. 0 for
  // a present that arrived after its window opened, which a wider window would
  // not have helped. Armed with the flip (ArmCommitTarget).
  window_target_ns_ = JudgedTargetNs(arrival, last_flip, refresh_ns_, window);
}

// ─── GL compositing helpers ──────────────────────────────────────────────

void DrmCompositor::CompositeLayerIntoFbo(GLuint target_fbo,
                                          GLuint src_tex,
                                          GLsizei src_w,
                                          GLsizei src_h,
                                          GLint dst_x,
                                          GLint dst_y,
                                          GLsizei dst_w,
                                          GLsizei dst_h,
                                          bool blend,
                                          bool flip_y,
                                          bool external) const {
  gl_compositor_->CompositeToFbo(target_fbo, /*src_fbo=*/0, src_tex, src_w,
                                 src_h, dst_x, dst_y, dst_w, dst_h, blend,
                                 flip_y, external);
}

// ─── GL fallback (no plane allocator) ────────────────────────────────────

bool DrmCompositor::FallbackTraceEnabled() {
  static const bool enabled =
      profiling::FrameProfile::Enabled("IVI_DRM_FALLBACK_TRACE");
  return enabled;
}

void DrmCompositor::LogGlFallbackSites(const char* const when) const {
  // Sites in file order with their share. Which site dominates is the whole
  // question: narrowing one bail-out buys nothing if another takes the frame
  // off the scene just as often.
  std::string sites;
  for (const auto& [line, hits] : fallback_sites_) {
    if (!sites.empty()) {
      sites += ' ';
    }
    sites += std::to_string(line) + ':' + std::to_string(hits);
  }
  if (sites.empty()) {
    sites = "none";
  }
  ihs::log::info("[DrmCompositor] gl fallback {} entries by call site ({}): {}",
                 fallback_entries_, when, sites);
}

void DrmCompositor::NoteGlFallbackSite(const int from_line) {
  if (!FallbackTraceEnabled()) {
    return;
  }
  ++fallback_sites_[from_line];
  if (++fallback_entries_ % kFallbackTraceWindow != 0) {
    return;
  }
  LogGlFallbackSites("running");
}

bool DrmCompositor::PresentViaGlFallback(const FlutterLayer** layers,
                                         const size_t count,
                                         const int from_line) {
  NoteGlFallbackSite(from_line);
  // The GL fallback composites into, and page-flips, the backend's own
  // (primary) gbm_surface/CRTC via DrmBackend::Present(). A secondary output
  // must not touch that -- doing so would render its frame onto the
  // primary display's CRTC and never clear its own flip -- so it composites
  // into buffers of its own and commits them on its own CRTC.
  if (!drives_vsync_) {
    return PresentOwnComposite(layers, count);
  }

  // Releases queued by the previous fallback present. Taken now, before the
  // composite below queues this frame's, and fired once Present has waited out
  // the flip that sampled them.
  //
  // This path had neither half. It queues in NoteGlComposited like the others
  // but never drained, so on a GL-fallback session -- which is every session
  // where the plane compositor is unavailable, and every session after the
  // fallback latches -- no GL-composited platform view ever got a buffer back
  // and its producer waited out the release-fence timeout on every frame. Same
  // defect as #530, one path over.
  // Composite at the repaint window, as the plane paths do. Depth 1 only:
  // Present below waits out the pending flip there anyway, and at depth 2 the
  // frame is meant to queue behind it rather than wait.
  PageFlipDraw drawn;
  if (backend_->cfg_.pipeline_depth < 2) {
    const bool latches = LatchesPlatformViews(layers, count);
    // Held for a platform view, a frame is late on purpose and not timed.
    if (presenting_.behind && !latches && catch_up_.WantsTime()) {
      drawn.scene_fence = CreateRenderFence();
    }
    if (backend_->WaitForPendingFlip()) {
      CatchUpPageFlip();
      drawn.scene = presenting_;
      drawn.waited_ns = NsNow();
      WaitForRepaintWindow(latches);
    }
  }

  std::vector<DeferredScanoutRelease> previous = TakeDeferredScanoutReleases();

  // Take the CRTC back from the scene: its last commit left the primary at
  // REFLECT_Y (for GL's bottom-up backing stores) and may have lit overlays,
  // and the legacy flip below changes neither.  A direct-overlay commit left
  // an overlay lit over the primary, and a composite of our own a primary that
  // need not be the one a legacy flip goes to.
  if ((scene_owns_crtc_ || atomic_owns_crtc_) && plane_registry_) {
    (void)WaitForPendingFlip();
    // The planes this output reserved are its own to hand back.
    std::vector<uint32_t> others = ReservedPlanesOnCard();
    others.erase(std::remove_if(others.begin(), others.end(),
                                [this](const uint32_t id) {
                                  return id == own_primary_id_ ||
                                         id == framed_primary_id_ ||
                                         id == framed_overlay_id_;
                                }),
                 others.end());
    homescreen::PlaneHandBack back = homescreen::PlanesToHandBack(
        plane_registry_->for_crtc(out_.crtc_index()), others);
    if (back.primary != 0) {
      backend_->ResetPlanesOnNextFlip(back.primary, std::move(back.off));
      scene_hold_pending_ = scene_holds_pv_;
    }
    scene_owns_crtc_ = false;
    atomic_owns_crtc_ = false;
    scene_stale_ = true;
  }

  if (!backend_->UseWindowSurface()) {
    return false;
  }
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glDisable(GL_SCISSOR_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  // Layers arrive in render space. Turned, each is drawn onto its panel rect
  // with its texture coordinates turned to match; FBO 0 is then the panel, so
  // the GL-y conversion below uses the panel's height.
  const std::optional<DisplayRotation> rotation = GpuRotation();
  const DisplayRotation* rot = rotation ? &*rotation : nullptr;
  const auto target_h = static_cast<GLint>(
      rot ? rot->panel_h : static_cast<int32_t>(out_.height()));
  bool composited_any = false;
  if (rot != nullptr) {
    composited_any = CompositeLayersTurned(0, target_h, /*top_first=*/false,
                                           *rot, layers, count);
  }
  for (size_t i = 0; rot == nullptr && i < count; ++i) {
    const FlutterLayer* layer = layers[i];
    if (!layer) {
      continue;
    }
    const bool blend = composited_any;
    if (layer->type == kFlutterLayerContentTypeBackingStore &&
        layer->backing_store) {
      auto* baton = static_cast<StoreBaton*>(layer->backing_store->user_data);
      if (baton && baton->store) {
        const auto* s = baton->store;
        if (blend && DrawPaintedStore(0, target_h, /*top_first=*/false, nullptr,
                                      *s, *layer)) {
          continue;
        }
        // A quad, not a blit: see CompositeLayerIntoFbo.
        gl_compositor_->CompositeToDefault(
            /*src_fbo=*/0, s->active().color_tex,
            static_cast<GLsizei>(s->width), static_cast<GLsizei>(s->height),
            static_cast<GLint>(layer->offset.x),
            static_cast<GLint>(layer->offset.y),
            static_cast<GLsizei>(layer->size.width),
            static_cast<GLsizei>(layer->size.height), blend);
        composited_any = true;
      }
    } else if (layer->type == kFlutterLayerContentTypePlatformView &&
               layer->platform_view) {
      std::shared_ptr<ICompositorSurface> surface_sp;
      {
        std::lock_guard<std::mutex> lock(surfaces_mu_);
        if (auto it = surfaces_.find(layer->platform_view->identifier);
            it != surfaces_.end()) {
          surface_sp = it->second;
        }
      }
      if (surface_sp) {
        // GL-composited this present: no plane. Report 0 so the DRM_PLANE grant
        // accessor reflects the fallback rather than a stale plane id (which
        // would read as the zero-GPU path still being honored).
        surface_sp->SetScanoutPlane(0);
        surface_sp->OnPresent(layer);
        const auto first = SingleLayerTexture(*surface_sp);
        if (!IsWholeImage(first, *layer)) {
          // FBO 0 of the gbm_surface: standard GL NDC, bottom-left origin.
          if (CompositeLayeredSurface(0, surface_sp, layer, target_h,
                                      /*target_top_first=*/false, blend,
                                      first ? &*first : nullptr,
                                      /*rotation=*/nullptr)) {
            composited_any = true;
          }
        } else if (const auto tex = first->name; tex != 0) {
          const auto sw = surface_sp->GetGlTextureWidth();
          const auto sh = surface_sp->GetGlTextureHeight();
          const auto dx = static_cast<GLint>(layer->offset.x);
          const auto dw = static_cast<GLsizei>(layer->size.width);
          const auto dh = static_cast<GLsizei>(layer->size.height);
          const auto dy = static_cast<GLint>(out_.height()) -
                          static_cast<GLint>(layer->offset.y) - dh;
          // GlFallback writes into FBO 0 (gbm_surface, standard GL NDC).
          // Flip only when the surface reports top-first storage.
          const bool flip_y = surface_sp->TextureIsTopFirst();
          const bool external = surface_sp->TextureIsExternalOes();
          gl_compositor_->CompositeToDefault(0, tex, sw, sh, dx, dy, dw, dh,
                                             blend, flip_y, external);
          composited_any = true;

          NoteGlComposited(surface_sp);
        }
      }
    }
  }

#if BUILD_HUD
  // Turned, the HUD is drawn here, last and over the picture, so it turns
  // with it. Present() would draw it straight onto the panel, unturned; it
  // leaves a rotated frame's HUD to this.
  if (rot != nullptr) {
    if (const unsigned int hud_tex = backend_->RenderHudTexture(
            clock_view_id_, static_cast<uint32_t>(rot->render_w),
            static_cast<uint32_t>(rot->render_h), out_.vrefresh())) {
      // Rendered into a GL framebuffer: its first row is the HUD's bottom.
      DrawTurned(0, target_h, /*top_first=*/false, *rot, hud_tex,
                 RectI{0, 0, rot->render_w, rot->render_h},
                 FlipRows(UvAffine{}), /*blend=*/true, /*external=*/false);
    }
  }
#endif

  gl_compositor_->ForgetTexture(0);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  ArmCommitTarget();
  const bool presented = backend_->Present();
  if (presented && drawn.scene.start_ns != 0) {
    if (drawn.scene_fence.valid()) {
      drawn.composite_fence = CreateRenderFence();
    }
    page_flip_ = std::move(drawn);
  }
  // Once the flip that turned the overlays off has landed, nothing the scene
  // holds is on screen.
  if (scene_hold_pending_ && backend_->PlanesHandedBack() &&
      backend_->WaitForPendingFlip()) {
    ReleaseSceneHold();
  }
  // Hand this frame's platform views to the flip that shows it, or report
  // them now for a frame shown with no flip to follow.
  bool immediate = false;
  if (const uint64_t serial = backend_->last_present_serial(&immediate);
      serial != 0) {
    presentation_.Commit(serial);
    if (immediate) {
      presentation_.Presented(serial, NowTime());
    }
  } else {
    presentation_.Discard();
  }
  // After Present, not before: its own WaitForPendingFlip is what confirms the
  // flip that sampled these completed. Fired even when the present failed --
  // the buffers are off the display either way, and holding them back would
  // stall the producer behind a frame that is never coming.
  FireDeferredScanoutReleases(previous);
  return presented;
}

// ─── Cursor staging + shared commit settle ──────────────────────────────

void DrmCompositor::DrawTurned(const GLuint fbo,
                               const GLint target_h,
                               const bool top_first,
                               const DisplayRotation& rot,
                               const GLuint tex,
                               const RectI& dst,
                               UvAffine uv,
                               const bool blend,
                               const bool external) {
  const RectI p = rot.ToPanel(dst);
  uv = rot.ToPanel(uv);
  GLint gl_y = target_h - p.y - p.h;
  if (top_first) {
    // GL's y = 0 is the target's top row, so the rect goes in unconverted and
    // the quad's t axis (top to bottom in window terms) turns over. As
    // GlCompositor::CompositeLayeredSurface does for a top-first target.
    gl_y = p.y;
    uv.tx += uv.c;
    uv.c = -uv.c;
    uv.ty += uv.d;
    uv.d = -uv.d;
  }
  gl_compositor_->CompositeLayerToFbo(fbo, tex, external, uv, p.x, gl_y, p.w,
                                      p.h, blend, /*opaque=*/false);
}

bool DrmCompositor::DrawPaintedStore(const GLuint fbo,
                                     const GLint target_h,
                                     const bool top_first,
                                     const DisplayRotation* const rot,
                                     const GbmBackingStore& store,
                                     const FlutterLayer& layer) {
  const auto sw = static_cast<int32_t>(store.width);
  const auto sh = static_cast<int32_t>(store.height);
  if (sw != static_cast<int32_t>(layer.size.width) ||
      sh != static_cast<int32_t>(layer.size.height)) {
    return false;
  }
  const std::optional<std::vector<RectI>> painted = PaintRects(layer, sw, sh);
  if (!painted) {
    return false;
  }
  const DisplayRotation none{0, static_cast<int32_t>(out_.width()),
                             static_cast<int32_t>(out_.height()),
                             static_cast<int32_t>(out_.width()),
                             static_cast<int32_t>(out_.height())};
  const auto ox = static_cast<int32_t>(layer.offset.x);
  const auto oy = static_cast<int32_t>(layer.offset.y);
  for (const RectI& r : *painted) {
    // A GL render target: its first row is the picture's bottom.
    DrawTurned(fbo, target_h, top_first, rot != nullptr ? *rot : none,
               store.active().color_tex, RectI{ox + r.x, oy + r.y, r.w, r.h},
               FlipRows(UvForRect(r, sw, sh)), /*blend=*/true,
               /*external=*/false);
  }
  return true;
}

bool DrmCompositor::CompositeLayersTurned(const GLuint fbo,
                                          const GLint target_h,
                                          const bool top_first,
                                          const DisplayRotation& rot,
                                          const FlutterLayer** layers,
                                          const size_t count) {
  // Layers arrive in render space; each is drawn onto its panel rect with its
  // texture coordinates turned to match. 0 degrees is the identity turn.
  const auto rect_of = [](const FlutterLayer* layer) {
    return RectI{static_cast<int32_t>(layer->offset.x),
                 static_cast<int32_t>(layer->offset.y),
                 static_cast<int32_t>(layer->size.width),
                 static_cast<int32_t>(layer->size.height)};
  };
  bool composited_any = false;
  for (size_t i = 0; i < count; ++i) {
    const FlutterLayer* layer = layers[i];
    if (!layer) {
      continue;
    }
    const bool blend = composited_any;
    if (layer->type == kFlutterLayerContentTypeBackingStore &&
        layer->backing_store) {
      auto* baton = static_cast<StoreBaton*>(layer->backing_store->user_data);
      if (baton && baton->store) {
        if (blend && DrawPaintedStore(fbo, target_h, top_first, &rot,
                                      *baton->store, *layer)) {
          continue;
        }
        // A GL render target: its first row is the picture's bottom.
        DrawTurned(fbo, target_h, top_first, rot,
                   baton->store->active().color_tex, rect_of(layer),
                   FlipRows(UvAffine{}), blend, /*external=*/false);
        composited_any = true;
      }
    } else if (layer->type == kFlutterLayerContentTypePlatformView &&
               layer->platform_view) {
      std::shared_ptr<ICompositorSurface> surface_sp;
      {
        std::lock_guard<std::mutex> lock(surfaces_mu_);
        if (auto it = surfaces_.find(layer->platform_view->identifier);
            it != surfaces_.end()) {
          surface_sp = it->second;
        }
      }
      if (!surface_sp) {
        continue;
      }
      // GL-composited this present: no plane (see PresentViaGlFallback).
      surface_sp->SetScanoutPlane(0);
      surface_sp->OnPresent(layer);
      const auto first = SingleLayerTexture(*surface_sp);
      if (!IsWholeImage(first, *layer)) {
        if (CompositeLayeredSurface(fbo, surface_sp, layer, target_h, top_first,
                                    blend, first ? &*first : nullptr, &rot)) {
          composited_any = true;
        }
      } else if (const auto tex = first->name; tex != 0) {
        DrawTurned(
            fbo, target_h, top_first, rot, tex, rect_of(layer),
            surface_sp->TextureIsTopFirst() ? UvAffine{} : FlipRows(UvAffine{}),
            blend, surface_sp->TextureIsExternalOes());
        composited_any = true;
        NoteGlComposited(surface_sp);
      }
    }
  }
  return composited_any;
}

bool DrmCompositor::EnsureOwnComposite() {
  if (own_composite_ready_ && comp_bufs_valid_) {
    return true;
  }
  if (own_composite_failed_) {
    return false;
  }
  if (own_composite_ready_) {
    // An extent change freed the composition buffers; the plane and its
    // properties are the same CRTC's as before.
    own_composite_ready_ = false;
    own_composite_failed_ = true;  // until the buffers are back
    if (!EnsureCompositionBuffers()) {
      return false;
    }
    own_composite_failed_ = false;
    own_composite_ready_ = true;
    return true;
  }
  own_composite_failed_ = true;  // until everything below succeeds
  if (!EnsurePlaneFormats()) {
    ihs::log::error(
        "[DrmCompositor] crtc={}: no plane registry; frames are dropped",
        out_.crtc_id());
    return false;
  }
  if (!modeset_) {
    auto ms = drm::modeset::Modeset::create(card_device(), out_.crtc_id(),
                                            out_.connector_id(), out_.mode());
    if (!ms) {
      ihs::log::error("[DrmCompositor] crtc={}: Modeset::create: {}",
                      out_.crtc_id(), ms.error().message());
      return false;
    }
    modeset_.emplace(std::move(*ms));
  }

  const std::vector<uint32_t> reserved = ReservedPlanesOnCard();
  const int fd = card_fd();
  for (const auto* p : plane_registry_->for_crtc(out_.crtc_index())) {
    if (p->type == drm::planes::DRMPlaneType::CURSOR) {
      continue;
    }
    if (p->type == drm::planes::DRMPlaneType::PRIMARY && own_primary_id_ == 0 &&
        std::find(reserved.begin(), reserved.end(), p->id) == reserved.end()) {
      own_primary_id_ = static_cast<uint32_t>(p->id);
    }
    (void)own_props_.cache_properties(fd, static_cast<uint32_t>(p->id),
                                      DRM_MODE_OBJECT_PLANE);
  }
  if (own_primary_id_ == 0) {
    ihs::log::error(
        "[DrmCompositor] crtc={}: no free primary plane; frames are dropped",
        out_.crtc_id());
    return false;
  }
  ReservePlanesOnCard({own_primary_id_});

  if (!EnsureCompositionBuffers()) {
    return false;
  }

  own_composite_failed_ = false;
  own_composite_ready_ = true;
  if (const auto rot = GpuRotation(); rot.has_value()) {
    ihs::log::info(
        "[DrmCompositor] crtc={}: GL composite on primary plane {}, turning "
        "{}x{} by {} onto the {}x{} panel",
        out_.crtc_id(), own_primary_id_, rot->render_w, rot->render_h,
        rot->degrees, rot->panel_w, rot->panel_h);
  } else {
    ihs::log::info("[DrmCompositor] crtc={}: GL composite on primary plane {}",
                   out_.crtc_id(), own_primary_id_);
  }
  return true;
}

// For scanout whatever the plane path decided.
bool DrmCompositor::EnsureCompositionBuffers() {
  if (comp_bufs_valid_) {
    return true;
  }
  const uint32_t format = out_.resolved().primary_format;
  for (auto& comp_buf : comp_bufs_) {
    if (!CreateGbmStore(comp_buf, out_.width(), out_.height(), format,
                        /*pool_size=*/1, /*force_scanout=*/true) ||
        !EnsureDrmFbId(comp_buf)) {
      ihs::log::error(
          "[DrmCompositor] crtc={}: no {}x{} scanout buffer to composite into",
          out_.crtc_id(), out_.width(), out_.height());
      for (auto& made : comp_bufs_) {
        DestroyGbmStore(made);
      }
      return false;
    }
  }
  comp_bufs_valid_ = true;
  return true;
}

bool DrmCompositor::PresentOwnComposite(const FlutterLayer** layers,
                                        const size_t count) {
  if (!EnsureOwnComposite()) {
    return true;  // ack to Flutter; nothing presented, primary untouched
  }
  if (!WaitForPendingFlip()) {
    return true;  // paused: the flip will not complete; skip the frame
  }
  WaitForRepaintWindow(LatchesPlatformViews(layers, count));
  DrainDeferredScanoutReleases();
  // The commit that took the CRTC back from the scene has landed, so nothing
  // the scene held is on screen any more.
  if (scene_hold_pending_) {
    ReleaseSceneHold();
  }

  auto& comp = comp_bufs_[comp_idx_];
  glBindFramebuffer(GL_FRAMEBUFFER, comp.fbo);
  glDisable(GL_SCISSOR_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glClearColor(0.0F, 0.0F, 0.0F, 1.0F);
  glClear(GL_COLOR_BUFFER_BIT);
  const DisplayRotation rot = GpuRotation().value_or(DisplayRotation{
      0, static_cast<int32_t>(out_.width()),
      static_cast<int32_t>(out_.height()), static_cast<int32_t>(out_.width()),
      static_cast<int32_t>(out_.height())});
  // A buffer KMS scans out directly: top row first.
  (void)CompositeLayersTurned(comp.fbo, static_cast<GLint>(out_.height()),
                              /*top_first=*/true, rot, layers, count);
#if BUILD_HUD
  if (const unsigned int hud_tex = backend_->RenderHudTexture(
          clock_view_id_, static_cast<uint32_t>(rot.render_w),
          static_cast<uint32_t>(rot.render_h), out_.vrefresh())) {
    // Rendered into a GL framebuffer: its first row is the HUD's bottom.
    DrawTurned(comp.fbo, static_cast<GLint>(out_.height()), /*top_first=*/true,
               rot, hud_tex, RectI{0, 0, rot.render_w, rot.render_h},
               FlipRows(UvAffine{}), /*blend=*/true, /*external=*/false);
  }
#endif
  if (gl_cursor_ != nullptr) {
    gl_cursor_->Draw(out_.width(), out_.height(), &rot, comp.fbo,
                     /*top_first=*/true);
  }
  gl_compositor_->ForgetTexture(comp.fbo);
  glFinish();
  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  drm::AtomicRequest req(card_device());
  if (!req.valid()) {
    ihs::log::warn("[DrmCompositor] crtc={}: AtomicRequest alloc failed",
                   out_.crtc_id());
    return true;
  }
  if (!plane_mode_set_ && modeset_) {
    if (auto r = modeset_->attach(req); !r) {
      ihs::log::warn("[DrmCompositor] crtc={}: modeset attach: {}",
                     out_.crtc_id(), r.error().message());
      return true;
    }
  }
  auto set = [&](const uint32_t obj, const char* name,
                 const uint64_t value) -> bool {
    auto pid = own_props_.property_id(obj, name);
    if (!pid) {
      return false;
    }
    return req.add_property(obj, *pid, value).has_value();
  };
  const uint32_t prim = own_primary_id_;
  const uint32_t fb_w = out_.width();
  const uint32_t fb_h = out_.height();
  if (!set(prim, "FB_ID", comp.active().drm_fb_id) ||
      !set(prim, "CRTC_ID", out_.crtc_id()) || !set(prim, "CRTC_X", 0) ||
      !set(prim, "CRTC_Y", 0) || !set(prim, "CRTC_W", out_.mode_width()) ||
      !set(prim, "CRTC_H", out_.mode_height()) || !set(prim, "SRC_X", 0) ||
      !set(prim, "SRC_Y", 0) ||
      !set(prim, "SRC_W", static_cast<uint64_t>(fb_w) << 16) ||
      !set(prim, "SRC_H", static_cast<uint64_t>(fb_h) << 16)) {
    ihs::log::warn("[DrmCompositor] crtc={}: primary plane {} properties",
                   out_.crtc_id(), prim);
    return true;
  }
  // The picture is already turned: whatever the scene or a previous session
  // left in the plane's rotation (REFLECT_Y for a bottom-up backing store)
  // goes back to none. Optional property.
  (void)set(prim, "rotation", DRM_MODE_ROTATE_0);

  // Every other plane on this CRTC off, as PresentFramed does, but for those
  // another view on this card owns.
  const std::vector<uint32_t> reserved = ReservedPlanesOnCard();
  for (const auto* p : plane_registry_->for_crtc(out_.crtc_index())) {
    if (p->type == drm::planes::DRMPlaneType::CURSOR || p->id == prim ||
        std::find(reserved.begin(), reserved.end(), p->id) != reserved.end()) {
      continue;
    }
    (void)set(static_cast<uint32_t>(p->id), "FB_ID", 0);
    (void)set(static_cast<uint32_t>(p->id), "CRTC_ID", 0);
  }

  // Taking the CRTC back from the scene: its buffers come back once this
  // commit's flip has landed (top of the next present).
  if (scene_owns_crtc_) {
    scene_hold_pending_ = scene_holds_pv_;
    scene_owns_crtc_ = false;
    scene_stale_ = true;
  }

  const bool blocking = !plane_mode_set_ || StageCursorInto(req);
  const uint32_t commit_flags =
      blocking ? DRM_MODE_ATOMIC_ALLOW_MODESET
               : (DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK);
  ScopedFlipArm arm(flip_pending_, backend_->vsync_, !blocking, drives_vsync_,
                    /*mirror_source_pending=*/false);
  ArmCommitTarget();
  ScopedPresentation pres(*this, blocking);
  if (auto r = req.commit(commit_flags, static_cast<IFlipSink*>(this)); !r) {
    if (r.error() != std::errc::permission_denied ||
        !paused_.load(std::memory_order_acquire)) {
      ihs::log::warn("[DrmCompositor] crtc={}: GL composite commit failed: {}",
                     out_.crtc_id(), r.error().message());
    }
    arm.Abort();
    pres.Abort();
    return true;
  }
  SettleAtomicCommit(arm, blocking);
  pres.Commit();
  atomic_owns_crtc_ = true;
  comp_idx_ ^= 1;
  return true;
}

void DrmCompositor::SetCursor(homescreen::DrmCursor* const cursor) {
  cursor_ = cursor;
#if HAVE_DRM_CURSOR
  if (cursor_ == nullptr) {
    return;
  }
  {
    const std::lock_guard<std::mutex> lock(scene_mu_);
    InstallCursorHook();
  }
  cursor_->SetMoveListener([this] { KickCursor(); });
  cursor_thread_ = std::thread([this] { CursorThread(); });
  ihs::log::info(
      "[DrmCompositor] HW cursor staged: moves ride the frames' commits, or "
      "one of their own when no frame is coming");
#endif
}

void DrmCompositor::InstallCursorHook() {
#if HAVE_DRM_CURSOR
  if (!scene_ || cursor_ == nullptr) {
    return;
  }
  // The scene's commit is NONBLOCK in steady state, so it cannot carry the
  // plane's first enable: that is left to a commit of the cursor's own.
  scene_->set_commit_hook(
      [this](drm::AtomicRequest& req) -> drm::expected<void, std::error_code> {
        (void)cursor_->StageEnabled(req);
        return {};
      });
#endif
}

void DrmCompositor::KickCursor() {
  {
    const std::lock_guard<std::mutex> lock(cursor_mu_);
    cursor_kicked_ = true;
  }
  cursor_cv_.notify_one();
}

void DrmCompositor::CursorThread() {
  std::optional<std::chrono::steady_clock::time_point> again;
  std::unique_lock<std::mutex> lock(cursor_mu_);
  while (!cursor_stop_) {
    const auto woken = [this] { return cursor_stop_ || cursor_kicked_; };
    if (again) {
      cursor_cv_.wait_until(lock, *again, woken);
    } else {
      cursor_cv_.wait(lock, woken);
    }
    if (cursor_stop_) {
      break;
    }
    cursor_kicked_ = false;
    lock.unlock();
    again = CommitCursorMove();
    lock.lock();
  }
}

std::optional<std::chrono::steady_clock::time_point>
DrmCompositor::CommitCursorMove() {
#if HAVE_DRM_CURSOR
  if (!cursor_->dirty()) {
    return std::nullopt;
  }
  // A present holds the scene: it stages the move, or kicks on letting go.
  const std::unique_lock<std::mutex> lock(scene_mu_, std::try_to_lock);
  if (!lock.owns_lock()) {
    return std::nullopt;
  }
  // Before the first frame's modeset, paused, or on the GL fallback's legacy
  // flips, there is nothing a commit of the cursor's own can go with. A flip
  // in flight kicks on completing.
  // A queued frame takes the move along.
  if (!plane_mode_set_ || fallback_latched_ || !planes_available_ ||
      queue_active_.load(std::memory_order_acquire) ||
      paused_.load(std::memory_order_acquire) ||
      flip_pending_.load(std::memory_order_acquire)) {
    return std::nullopt;
  }
  // A frame on its way carries the move, and a commit now would take the
  // vblank it is aiming for. One is coming while Flutter waits for a vsync,
  // or for two refreshes after it was handed one with no frame since; a
  // framework with nothing to draw sends none, so look again after that.
  auto& vsync = backend_->vsync_;
  const uint64_t period = refresh_ns_ != 0 ? refresh_ns_ : 16'666'667;
  const uint64_t now = NowTime().ust_ns;
  const auto in = [](const uint64_t ns) {
    return std::chrono::steady_clock::now() + std::chrono::nanoseconds(ns);
  };
  if (vsync.HasParkedBaton()) {
    return in(period);
  }
  const uint64_t started = vsync.LastDeliveredFrameStartNs();
  if (started > last_frame_commit_ns_.load(std::memory_order_acquire) &&
      now < started + 2 * period) {
    return in(started + 2 * period - now);
  }

  drm::AtomicRequest req(card_device());
  bool needs_modeset = false;
  if (!req.valid() || !cursor_->Stage(req, &needs_modeset)) {
    return std::nullopt;
  }
  // The plane's first enable is a blocking ALLOW_MODESET with no event, as
  // a frame's is (StageCursorInto).
  ScopedFlipArm arm(flip_pending_, vsync, !needs_modeset, drives_vsync_,
                    /*mirror_source_pending=*/false);
  const uint32_t flags =
      needs_modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET
                    : (DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK);
  if (auto r = req.commit(flags, static_cast<IFlipSink*>(&cursor_flip_sink_));
      !r) {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) {
      ihs::log::warn("[DrmCompositor] cursor commit: {} (logged once)",
                     r.error().message());
    }
    return std::nullopt;
  }
  arm.Commit();
#endif
  return std::nullopt;
}

void DrmCompositor::CursorFlipSink::OnFlipEvent(
    const unsigned int /*sequence*/,
    const unsigned int /*tv_sec*/,
    const unsigned int /*tv_usec*/) {
  owner_.flip_pending_.store(false, std::memory_order_release);
  owner_.WakeFlipWaiters();
  // A baton Flutter asked for during the flip waited for it.
  if (owner_.drives_vsync_) {
    (void)owner_.backend_->vsync_.DeliverParkedBaton();
  }
  owner_.KickCursor();
}

bool DrmCompositor::StageCursorInto(drm::AtomicRequest& req) {
#if HAVE_DRM_CURSOR
  bool needs_modeset = false;
  if (cursor_ != nullptr) {
    (void)cursor_->Stage(req, &needs_modeset);
  }
  return needs_modeset;
#else
  (void)req;
  return false;
#endif
}

void DrmCompositor::SettleAtomicCommit(ScopedFlipArm& arm,
                                       const bool blocking) {
  if (blocking) {
    // A blocking commit (initial modeset or a cursor first-enable) lands
    // synchronously with no PAGE_FLIP_EVENT. The genuine first modeset
    // also latches plane_mode_set_ and verifies the pipe. Either way the
    // baton Flutter requested while we built this frame must be returned
    // inline (the asio flip path won't fire). DeliverParkedBaton marshals via
    // the platform task runner (we're on the rasterizer thread).
    if (!plane_mode_set_) {
      plane_mode_set_ = true;
      VerifyPipeRunning();
    }
    flip_pending_.store(false, std::memory_order_release);
    // The baton is the primary's: a secondary output's first modeset handing
    // it back would pace the engine to the wrong CRTC.
    if (drives_vsync_) {
      (void)backend_->vsync_.DeliverParkedBaton();
    }
  } else {
    // The latch went up before the ioctl (ScopedFlipArm); all that is left is
    // to stop the arm disarming it at scope exit. Raising it here instead is
    // the race: the flip reader may already have cleared it (#649).
    arm.Commit();
  }
}

// ─── Framed-mode present (primary BG + overlay content) ─────────────────

bool DrmCompositor::CompositeFramed(const GbmBackingStore& comp,
                                    const FlutterLayer** layers,
                                    const size_t count) {
  // Composite every Flutter layer into the current comp buffer. Same
  // pixel work as PresentViaGlFallback, but the destination is the GBM
  // BO we'll scan out on the overlay rather than FBO 0.
  glBindFramebuffer(GL_FRAMEBUFFER, comp.fbo);
  glDisable(GL_SCISSOR_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  struct PvProbe {
    size_t layer_idx;
    int64_t id;
    GLint cx;
    GLint cy;
    std::array<uint8_t, 4> after_pv;
  };
  std::vector<PvProbe> pv_probes;

  auto read_px = [&](GLint x, GLint y) -> std::array<uint8_t, 4> {
    std::array<uint8_t, 4> px{};
    glBindFramebuffer(GL_FRAMEBUFFER, comp.fbo);
    glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    return px;
  };

  bool composited_any = false;
  for (size_t i = 0; i < count; ++i) {
    const FlutterLayer* layer = layers[i];
    if (!layer) {
      continue;
    }
    const bool blend = composited_any;
    if (layer->type == kFlutterLayerContentTypeBackingStore &&
        layer->backing_store) {
      auto* baton = static_cast<StoreBaton*>(layer->backing_store->user_data);
      if (baton && baton->store) {
        const auto* s = baton->store;
        if (backend_->cfg_.debug_backend) {
          ihs::log::debug(
              "[DrmCompositor] framed layer[{}] BS src={}x{} "
              "offset=({:.1f},{:.1f}) size={:.1f}x{:.1f} blend={}",
              i, s->width, s->height, layer->offset.x, layer->offset.y,
              layer->size.width, layer->size.height, blend);
        }
        // comp.fbo is scanned out top row first.
        if (blend &&
            DrawPaintedStore(comp.fbo, static_cast<GLint>(out_.height()),
                             /*top_first=*/true, nullptr, *s, *layer)) {
          continue;
        }
        CompositeLayerIntoFbo(comp.fbo, s->active().color_tex,
                              static_cast<GLsizei>(s->width),
                              static_cast<GLsizei>(s->height),
                              static_cast<GLint>(layer->offset.x),
                              static_cast<GLint>(layer->offset.y),
                              static_cast<GLsizei>(layer->size.width),
                              static_cast<GLsizei>(layer->size.height), blend,
                              /*flip_y=*/true);
        composited_any = true;
        if (backend_->cfg_.debug_backend && !pv_probes.empty()) {
          for (const auto& p : pv_probes) {
            auto px = read_px(p.cx, p.cy);
            ihs::log::debug(
                "[DrmCompositor] probe PV id={} @({},{}) after BS layer[{}] "
                "rgba=({},{},{},{})",
                p.id, p.cx, p.cy, i, px[0], px[1], px[2], px[3]);
          }
        }
      } else if (backend_->cfg_.debug_backend) {
        ihs::log::debug(
            "[DrmCompositor] framed layer[{}] BS SKIPPED (baton/store null)",
            i);
      }
    } else if (layer->type == kFlutterLayerContentTypePlatformView &&
               layer->platform_view) {
      std::shared_ptr<ICompositorSurface> surface_sp;
      size_t surfaces_size = 0;
      {
        std::lock_guard<std::mutex> lock(surfaces_mu_);
        surfaces_size = surfaces_.size();
        if (auto it = surfaces_.find(layer->platform_view->identifier);
            it != surfaces_.end()) {
          surface_sp = it->second;
        }
      }
      if (!surface_sp) {
        if (backend_->cfg_.debug_backend) {
          ihs::log::debug(
              "[DrmCompositor] framed layer[{}] PV id={} SKIPPED (no "
              "registered surface; registry size={})",
              i, layer->platform_view->identifier, surfaces_size);
        }
      } else {
        surface_sp->OnPresent(layer);
        const auto first = SingleLayerTexture(*surface_sp);
        if (!IsWholeImage(first, *layer)) {
          // comp.fbo is scanned out top row first (see below).
          surface_sp->SetScanoutPlane(0);
          if (CompositeLayeredSurface(comp.fbo, surface_sp, layer,
                                      /*fb_height=*/0,
                                      /*target_top_first=*/true, blend,
                                      first ? &*first : nullptr)) {
            composited_any = true;
          }
          continue;
        }
        const auto tex = first->name;
        if (tex == 0) {
          if (backend_->cfg_.debug_backend) {
            ihs::log::debug(
                "[DrmCompositor] framed layer[{}] PV id={} SKIPPED "
                "(GetGlTextureName=0)",
                i, layer->platform_view->identifier);
          }
        } else {
          // comp.fbo has KMS-inverted NDC-y vs. GL's window convention.
          // GL-native (bottom-first) sources need flip_y=true; top-first
          // sources (e.g. NV12 dmabuf or pre-flipped YUV shader) need
          // flip_y=false so their already-top-down bytes land right-side-up.
          const bool flip_y = !surface_sp->TextureIsTopFirst();
          // GL-composited into the framed buffer: no plane. Report 0 for the
          // same reason PresentViaGlFallback does -- otherwise the DRM_PLANE
          // grant accessor keeps whatever plane id the scene path last set, and
          // anything keyed on "is this view on a plane" reads a stale yes.
          surface_sp->SetScanoutPlane(0);
          NoteGlComposited(surface_sp);
          if (backend_->cfg_.debug_backend) {
            ihs::log::debug(
                "[DrmCompositor] framed layer[{}] PV id={} tex={} "
                "src={}x{} offset=({:.1f},{:.1f}) size={:.1f}x{:.1f} "
                "blend={} flip_y={} top_first={} external={}",
                i, layer->platform_view->identifier, tex,
                surface_sp->GetGlTextureWidth(),
                surface_sp->GetGlTextureHeight(), layer->offset.x,
                layer->offset.y, layer->size.width, layer->size.height, blend,
                flip_y, surface_sp->TextureIsTopFirst(),
                surface_sp->TextureIsExternalOes());
          }
          CompositeLayerIntoFbo(comp.fbo, tex, surface_sp->GetGlTextureWidth(),
                                surface_sp->GetGlTextureHeight(),
                                static_cast<GLint>(layer->offset.x),
                                static_cast<GLint>(layer->offset.y),
                                static_cast<GLsizei>(layer->size.width),
                                static_cast<GLsizei>(layer->size.height), blend,
                                flip_y, surface_sp->TextureIsExternalOes());
          composited_any = true;
          if (backend_->cfg_.debug_backend) {
            const auto cx =
                static_cast<GLint>(layer->offset.x + layer->size.width / 2.0);
            const auto cy =
                static_cast<GLint>(layer->offset.y + layer->size.height / 2.0);
            auto px = read_px(cx, cy);
            ihs::log::debug(
                "[DrmCompositor] probe PV id={} @({},{}) after-PV "
                "rgba=({},{},{},{})",
                layer->platform_view->identifier, cx, cy, px[0], px[1], px[2],
                px[3]);
            pv_probes.push_back(
                {i, layer->platform_view->identifier, cx, cy, px});
          }
        }
      }
    } else if (backend_->cfg_.debug_backend) {
      ihs::log::debug("[DrmCompositor] framed layer[{}] unhandled type={}", i,
                      static_cast<int>(layer->type));
    }
  }
  if (backend_->cfg_.debug_backend && !pv_probes.empty()) {
    for (const auto& p : pv_probes) {
      auto px = read_px(p.cx, p.cy);
      const bool changed = px != p.after_pv;
      ihs::log::debug(
          "[DrmCompositor] probe PV id={} @({},{}) after-all "
          "rgba=({},{},{},{}) was=({},{},{},{}) {}",
          p.id, p.cx, p.cy, px[0], px[1], px[2], px[3], p.after_pv[0],
          p.after_pv[1], p.after_pv[2], p.after_pv[3],
          changed ? "(OVERWRITTEN)" : "(unchanged)");
    }
  }

#if BUILD_HUD
  // Composite the debug HUD over the framed content (comp.fbo is content-sized
  // and KMS-inverted, so flip_y like the app layers). Sits in the content area,
  // not the letterbox border.
  const auto comp_w = static_cast<GLsizei>(out_.width());
  const auto comp_h = static_cast<GLsizei>(out_.height());
  if (const unsigned int hud_tex = backend_->RenderHudTexture(
          clock_view_id_, out_.width(), out_.height(), out_.vrefresh())) {
    glBindFramebuffer(GL_FRAMEBUFFER, comp.fbo);
    CompositeLayerIntoFbo(comp.fbo, hud_tex, comp_w, comp_h, 0, 0, comp_w,
                          comp_h, /*blend=*/true, /*flip_y=*/true);
  }
#endif

  gl_compositor_->ForgetTexture(comp.fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  return composited_any;
}

GbmBackingStore* DrmCompositor::FramedDirectStore(const FlutterLayer** layers,
                                                  const size_t count) const {
#if BUILD_HUD
  if (backend_->HudEnabled()) {
    return nullptr;  // drawn into the composite
  }
#endif
  if (!framed_direct_ || framed_direct_refused_ || count != 1 ||
      layers[0] == nullptr ||
      layers[0]->type != kFlutterLayerContentTypeBackingStore ||
      layers[0]->backing_store == nullptr) {
    return nullptr;
  }
  const FlutterLayer& layer = *layers[0];
  const auto* baton = static_cast<StoreBaton*>(layer.backing_store->user_data);
  GbmBackingStore* store = baton != nullptr ? baton->store : nullptr;
  // One that fills the content as it is.
  if (store == nullptr || store->width != out_.width() ||
      store->height != out_.height() || layer.offset.x != 0.0 ||
      layer.offset.y != 0.0 ||
      layer.size.width != static_cast<double>(store->width) ||
      layer.size.height != static_cast<double>(store->height) ||
      !EnsureDrmFbId(*store)) {
    return nullptr;
  }
  return store;
}

bool DrmCompositor::PresentFramed(const FlutterLayer** layers,
                                  const size_t count) {
  // Frame profile fence posts: t0 entry → t1 post-wait → t2 post-compose
  // → t3 post-TEST_ONLY → t4 post-commit. All in monotonic ns. Cheap
  // enough (~30 ns per call) to leave unconditional; only the bookkeep
  // + summary log are gated on IVI_DRM_PROFILE.
  const bool profile = ProfileEnabled();
  const uint64_t t0 = profile ? NsNow() : 0;

  if (!WaitForPendingFlip()) {
    return PresentViaGlFallback(layers, count);
  }
  RetireSceneFence();
  WaitForRepaintWindow(LatchesPlatformViews(layers, count));

  // The previous frame's flip has completed, so anything held for a post-flip
  // release is off the plane -- return it to its producer.
  // PresentLayersViaScene does the same after its own flip wait; this path did
  // not, so a release deferred here was queued and never fired, and the
  // producer waited out its fence timeout on every frame (#530).
  DrainDeferredScanoutReleases();

  const uint64_t t1 = profile ? NsNow() : 0;

  // A store of Flutter's that fills the content goes on the plane as it is.
  // Anything else is drawn into a buffer of ours first.
  GbmBackingStore* const direct = FramedDirectStore(layers, count);
  if (direct == nullptr && !EnsureCompositionBuffers()) {
    fallback_latched_ = true;
    return PresentViaGlFallback(layers, count);
  }
  GbmBackingStore& shown = direct != nullptr ? *direct : comp_bufs_[comp_idx_];
  const bool composited_any =
      direct != nullptr || CompositeFramed(shown, layers, count);

  if (backend_->cfg_.debug_backend) {
    ihs::log::debug(
        "[DrmCompositor] framed frame: layers={} composited={} direct={} "
        "comp_idx={} fb={}",
        count, composited_any, direct != nullptr, comp_idx_,
        shown.active().drm_fb_id);
  }

  // ── Build the atomic request ──

  drm::AtomicRequest req(card_device());
  if (!req.valid()) {
    ihs::log::warn("[DrmCompositor] framed: AtomicRequest alloc failed");
    return PresentViaGlFallback(layers, count);
  }

  const uint32_t crtc_id = out_.crtc_id();
  const uint32_t mode_w = out_.mode_width();
  const uint32_t mode_h = out_.mode_height();
  const uint32_t fb_w = out_.width();
  const uint32_t fb_h = out_.height();
  const int32_t lx = static_cast<int32_t>(mode_w - fb_w) / 2;
  const int32_t ly = static_cast<int32_t>(mode_h - fb_h) / 2;

  const bool dump = backend_->cfg_.debug_backend && !plane_mode_set_;
  if (dump) {
    ihs::log::debug(
        "[DrmCompositor] framed commit: crtc={} primary={} overlay={} "
        "mode={}x{} fb={}x{} offset=({},{})",
        crtc_id, framed_primary_id_, framed_overlay_id_, mode_w, mode_h, fb_w,
        fb_h, lx, ly);
  }

  // First commit only: attach MODE_ID / ACTIVE / Connector.CRTC_ID so
  // the kernel actually powers up the pipe. Plane writes alone don't
  // activate the CRTC.
  if (!plane_mode_set_ && modeset_) {
    if (auto r = modeset_->attach(req); !r) {
      ihs::log::warn("[DrmCompositor] framed: modeset attach: {}",
                     r.error().message());
      return PresentViaGlFallback(layers, count);
    }
    if (dump) {
      ihs::log::debug(
          "[DrmCompositor] framed commit: modeset_->attach() done "
          "(CRTC.ACTIVE/MODE_ID + connector.CRTC_ID)");
    }
  }

  // Helper: write one property or bail into the GL fallback. Property
  // lookups hit the in-memory cache populated in InitFramedMode, so
  // this is fast. When `dump` is set (first commit + debug_backend), also
  // log each write so a failed commit can be post-mortemed without
  // re-running under strace.
  auto set = [&](const uint32_t obj, const char* name,
                 const uint64_t value) -> bool {
    auto pid = framed_props_.property_id(obj, name);
    if (!pid) {
      ihs::log::warn("[DrmCompositor] framed: property {}.{} missing: {}", obj,
                     name, pid.error().message());
      return false;
    }
    if (auto r = req.add_property(obj, *pid, value); !r) {
      ihs::log::warn("[DrmCompositor] framed: add_property {}.{}: {}", obj,
                     name, r.error().message());
      return false;
    }
    if (dump) {
      ihs::log::debug("[DrmCompositor] framed prop: obj={} pid={} {}={}", obj,
                      *pid, name, value);
    }
    return true;
  };

  auto log_raw = [&](const uint32_t obj, const uint32_t pid, const char* name,
                     const uint64_t value) {
    if (dump) {
      ihs::log::debug("[DrmCompositor] framed prop: obj={} pid={} {}={}", obj,
                      pid, name, value);
    }
  };

  // Primary: persistent mode-sized opaque BG covering the whole CRTC.
  // Kept on every frame, so amdgpu DC sees "primary covers CRTC".
  if (!set(framed_primary_id_, "FB_ID", bg_store_.active().drm_fb_id) ||
      !set(framed_primary_id_, "CRTC_ID", crtc_id) ||
      !set(framed_primary_id_, "CRTC_X", 0) ||
      !set(framed_primary_id_, "CRTC_Y", 0) ||
      !set(framed_primary_id_, "CRTC_W", mode_w) ||
      !set(framed_primary_id_, "CRTC_H", mode_h) ||
      !set(framed_primary_id_, "SRC_X", 0) ||
      !set(framed_primary_id_, "SRC_Y", 0) ||
      !set(framed_primary_id_, "SRC_W", static_cast<uint64_t>(mode_w) << 16) ||
      !set(framed_primary_id_, "SRC_H", static_cast<uint64_t>(mode_h) << 16)) {
    return PresentViaGlFallback(layers, count);
  }
  // zpos may be immutable on some drivers (amdgpu primary = [2,2]).
  // The kernel rejects any atomic write to an IMMUTABLE property with
  // -EINVAL regardless of value, so skip the write when the cached flags
  // say it's immutable. Missing property is benign.
  if (auto pid = framed_props_.property_id(framed_primary_id_, "zpos")) {
    if (const auto immut =
            framed_props_.is_immutable(framed_primary_id_, "zpos");
        !immut || !*immut) {
      (void)req.add_property(framed_primary_id_, *pid, primary_zpos_);
      log_raw(framed_primary_id_, *pid, "zpos", primary_zpos_);
    }
  }

  // Overlay: carries the content, centered on the CRTC.
  if (!set(framed_overlay_id_, "FB_ID", shown.active().drm_fb_id) ||
      !set(framed_overlay_id_, "CRTC_ID", crtc_id) ||
      !set(framed_overlay_id_, "CRTC_X",
           static_cast<uint64_t>(static_cast<int64_t>(lx))) ||
      !set(framed_overlay_id_, "CRTC_Y",
           static_cast<uint64_t>(static_cast<int64_t>(ly))) ||
      !set(framed_overlay_id_, "CRTC_W", fb_w) ||
      !set(framed_overlay_id_, "CRTC_H", fb_h) ||
      !set(framed_overlay_id_, "SRC_X", 0) ||
      !set(framed_overlay_id_, "SRC_Y", 0) ||
      !set(framed_overlay_id_, "SRC_W", static_cast<uint64_t>(fb_w) << 16) ||
      !set(framed_overlay_id_, "SRC_H", static_cast<uint64_t>(fb_h) << 16)) {
    return PresentViaGlFallback(layers, count);
  }
  // Flutter draws bottom row first, a composite is top row first.  The property
  // is there wherever a store has been shown.
  if (framed_direct_ &&
      !set(framed_overlay_id_, "rotation",
           direct == nullptr ? DRM_MODE_ROTATE_0
           : std::exchange(refuse_framed_direct_for_test_, false)
               ? 0  // no angle: the kernel refuses it
               : DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_Y)) {
    return PresentViaGlFallback(layers, count);
  }
  if (auto pid = framed_props_.property_id(framed_overlay_id_, "zpos")) {
    if (const auto immut =
            framed_props_.is_immutable(framed_overlay_id_, "zpos");
        !immut || !*immut) {
      (void)req.add_property(framed_overlay_id_, *pid, framed_overlay_zpos_);
      log_raw(framed_overlay_id_, *pid, "zpos", framed_overlay_zpos_);
    }
  }

  // Disable every other non-cursor plane on this CRTC so the commit
  // doesn't inherit stale FB/CRTC/zpos from fbcon or a prior session --
  // except planes another view on this card owns. Shared overlays are valid
  // for our CRTC too, so disabling one would blank the co-tenant view. Checked
  // at commit (both views have reserved by steady state; a co-tenant that has
  // not reserved yet is not scanning out, so disabling it is harmless).
  const std::vector<uint32_t> reserved = ReservedPlanesOnCard();
  for (const auto* p : plane_registry_->for_crtc(out_.crtc_index())) {
    if (p->type == drm::planes::DRMPlaneType::CURSOR) {
      continue;
    }
    if (p->id == framed_primary_id_ || p->id == framed_overlay_id_) {
      continue;
    }
    if (std::find(reserved.begin(), reserved.end(), p->id) != reserved.end()) {
      continue;
    }
    if (auto fb_pid = framed_props_.property_id(p->id, "FB_ID")) {
      (void)req.add_property(p->id, *fb_pid, 0);
      log_raw(p->id, *fb_pid, "FB_ID(disable)", 0);
    }
    if (auto crtc_pid = framed_props_.property_id(p->id, "CRTC_ID")) {
      (void)req.add_property(p->id, *crtc_pid, 0);
      log_raw(p->id, *crtc_pid, "CRTC_ID(disable)", 0);
    }
  }

  // ── Commit ──

  if (backend_->cfg_.debug_backend) {
    backend_->flip_submit_ns_ = LibFlutterEngine->GetCurrentTime();
  }

  // Stage the HW cursor into this commit so it rides the same atomic flip
  // instead of issuing its own (a separate cursor commit on this CRTC
  // starves the compositor's PAGE_FLIP_EVENT on nvidia-drm). The cursor's
  // first plane-enable needs ALLOW_MODESET, which can't be NONBLOCK on
  // most drivers, so fold it into a blocking commit for that one frame —
  // exactly how the initial modeset is handled.
  const bool blocking = !plane_mode_set_ || StageCursorInto(req);
  const uint32_t commit_flags =
      blocking ? DRM_MODE_ATOMIC_ALLOW_MODESET
               : (DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK);

  // As on the scene path: with a fence the kernel waits for the GPU behind the
  // commit and this thread goes on; a blocking commit would wait anyway.
  drm::sync::SyncFence fence;
  if (!blocking && out_.resolved().scene_fence && FenceSceneFrame({&shown})) {
    fence = std::exchange(shown.acquire_fence, {});
    const auto pid =
        framed_props_.property_id(framed_overlay_id_, "IN_FENCE_FD");
    if (!pid || !req.add_property(framed_overlay_id_, *pid,
                                  static_cast<uint64_t>(fence.fd()))) {
      fence = {};
    }
  }
  const bool fenced = fence.valid();
  if (!fenced) {
    glFinish();
  }

  // Profile fence post: end of compose / req build, just before the
  // optional TEST_ONLY probe + the real commit.
  const uint64_t t2 = profile ? NsNow() : 0;

  // Debug-only TEST_ONLY probe on the very first commit so a failed
  // real commit can be attributed to validation (EINVAL returned here)
  // vs. page-flip/driver dispatch. No side effect if the test succeeds.
  if (dump) {
    constexpr uint32_t test_flags =
        DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET;
    if (auto r = req.test(test_flags); !r) {
      ihs::log::warn(
          "[DrmCompositor] framed TEST_ONLY commit failed ({}); real commit "
          "will likely fail with the same error",
          r.error().message());
    } else {
      ihs::log::debug("[DrmCompositor] framed TEST_ONLY commit passed");
    }
  }
  const uint64_t t3 = profile ? NsNow() : 0;

  if (dump) {
    ihs::log::debug("[DrmCompositor] framed commit: flags=0x{:x}",
                    commit_flags);
  }

  // Arm before the ioctl: a NONBLOCK commit's event can be dispatched before
  // we get back here, and a latch raised afterwards is a latch for a flip
  // that already retired (#649). The arm disarms itself on every exit below
  // that does not reach SettleAtomicCommit.
  // The slot generation goes first for the same reason.
  ScopedSlotPublish slots(*this, ActiveSlotsOf({direct}), !blocking);
  ScopedFlipArm arm(flip_pending_, backend_->vsync_, !blocking, drives_vsync_,
                    /*mirror_source_pending=*/false);
  ArmCommitTarget();
  flip_fenced_.store(fenced, std::memory_order_release);
  committed_ = fenced ? presenting_ : DrawTime{};
  // Staged before the ioctl for the same reason as the latch: an early
  // event reads atomic_serial_ to name what it showed.
  ScopedPresentation pres(*this, blocking);
  if (auto r = req.commit(commit_flags, static_cast<IFlipSink*>(this)); !r) {
    if (r.error() == std::errc::permission_denied) {
      // EACCES races: paused_ might be set already (steady-state pause)
      // or not yet (kernel revoked before libseat's disable_seat reached
      // us). Either way, skip the frame; in the still-active-flag case
      // log a warning so an unexpected revoke is still visible.
      if (!paused_.load(std::memory_order_acquire)) {
        ihs::log::warn(
            "[DrmCompositor] framed commit: master revoked (EACCES); skip "
            "frame");
      }
      return false;
    }
    if (direct != nullptr) {
      // The composite has shown on this plane wherever framed mode works.
      ihs::log::warn(
          "[DrmCompositor] framed: plane {} refused Flutter's buffer ({}); "
          "compositing from here on",
          framed_overlay_id_, r.error().message());
      framed_direct_refused_ = true;
      arm.Abort();
      pres.Abort();
      slots.Abort();
      return false;  // the caller presents it again, composited
    }
    ihs::log::warn(
        "[DrmCompositor] framed atomic commit failed ({}); latching GL "
        "fallback",
        r.error().message());
    ihs::log::error(
        "[DrmCompositor] framed config ({}x{} on {}x{} mode) requires atomic "
        "plane support; GL fallback cannot letterbox. Next Present will fail.",
        fb_w, fb_h, mode_w, mode_h);
    fallback_latched_ = true;
    // Before the fallback, not at scope exit: PresentViaGlFallback waits out
    // the latch, so leaving it armed would burn the full timeout.
    arm.Abort();
    pres.Abort();
    return PresentViaGlFallback(layers, count);
  }

  SettleAtomicCommit(arm, blocking);
  pres.Commit();
  slots.Commit();
  if (direct != nullptr) {
    ++framed_direct_frames_;
    RotateShownStore(*direct, slots.slots(), blocking);
  } else {
    comp_idx_ ^= 1;
  }

  if (profile && profile_) {
    const uint64_t t4 = NsNow();
    profile_->p.account(t1 - t0, t2 - t1, t3 - t2, t4 - t3, t4 - t0);
    if (profile_->p.frames >= kProfileWindow) {
      const auto& s = profile_->p;
      const auto ms = [&](uint64_t ns_sum) {
        return static_cast<double>(ns_sum) /
               (static_cast<double>(s.frames) * 1e6);
      };
      const auto ms_max = [](uint64_t ns) {
        return static_cast<double>(ns) / 1e6;
      };
      // Debug, not info: repeats every window for the life of the process.
      ihs::log::debug(
          "[DrmCompositor] framed profile (n={}): "
          "wait={:.2f}ms (max {:.2f})  compose={:.2f}ms (max {:.2f})  "
          "test={:.2f}ms (max {:.2f})  commit={:.2f}ms (max {:.2f})  "
          "total={:.2f}ms (max {:.2f})",
          s.frames, ms(s.wait_sum_ns), ms_max(s.wait_max_ns),
          ms(s.compose_sum_ns), ms_max(s.compose_max_ns), ms(s.test_sum_ns),
          ms_max(s.test_max_ns), ms(s.commit_sum_ns), ms_max(s.commit_max_ns),
          ms(s.total_sum_ns), ms_max(s.total_max_ns));
      profile_->p.reset();
    }
  }
  return true;
}

// ─── Post-modeset pipe verification ──────────────────────────────────────

void DrmCompositor::VerifyVblankAdvances(const int fd,
                                         const uint32_t crtc_id,
                                         const uint32_t vrefresh) {
  // ── Vblank sequence probe ──
  // ACTIVE=1 and a bound FB don't guarantee the pipe is *ticking*.
  // drmCrtcGetSequence reports the vblank counter — sample before, sleep
  // ~2 refresh periods, sample after. No advance ⇒ pipe stuck (DPMS off,
  // wrong connector, format mismatch, driver silent-accept bug). This is
  // the definitive "is scanout alive" test.
  uint64_t seq_before = 0;
  uint64_t ns_before = 0;
  if (drmCrtcGetSequence(fd, crtc_id, &seq_before, &ns_before) != 0) {
    ihs::log::warn(
        "[DrmCompositor] pipe-check: drmCrtcGetSequence unsupported or "
        "failed ({}); skipping vblank probe",
        std::strerror(errno));
    return;
  }
  const useconds_t sleep_us = 2'000'000u / vrefresh;  // 2 refresh periods
  ::usleep(sleep_us);
  uint64_t seq_after = 0;
  uint64_t ns_after = 0;
  if (drmCrtcGetSequence(fd, crtc_id, &seq_after, &ns_after) != 0) {
    ihs::log::warn("[DrmCompositor] pipe-check: drmCrtcGetSequence (after): {}",
                   std::strerror(errno));
    return;
  }
  if (seq_after == seq_before) {
    ihs::log::error(
        "[DrmCompositor] pipe-check: vblank sequence did NOT advance over "
        "~{} ms (seq={}). CRTC {} is not scanning out — PAGE_FLIP_EVENTs "
        "will never fire. Likely causes: connector DPMS off, wrong "
        "connector bound, primary format/modifier unsupported for scanout, "
        "or driver silent-accept bug.",
        sleep_us / 1000, seq_before, crtc_id);
  } else {
    ihs::log::info(
        "[DrmCompositor] pipe-check: vblank advanced {} → {} ({} frames in "
        "~{} ms) — pipe is live",
        seq_before, seq_after, seq_after - seq_before, sleep_us / 1000);
  }
}

void DrmCompositor::VerifyPipeRunning() {
  const int fd = card_fd();
  const uint32_t crtc_id = out_.crtc_id();

  // ── CRTC.ACTIVE readback ──
  // Walk CRTC properties looking for "ACTIVE". If we can't find it or
  // it's 0, the kernel didn't actually bring the pipe up despite our
  // ALLOW_MODESET commit returning success.
  uint64_t crtc_active = 0;
  bool crtc_active_found = false;
  if (auto* props =
          drmModeObjectGetProperties(fd, crtc_id, DRM_MODE_OBJECT_CRTC)) {
    for (uint32_t i = 0; i < props->count_props; ++i) {
      if (auto* p = drmModeGetProperty(fd, props->props[i])) {
        if (std::string_view(p->name) == "ACTIVE") {
          crtc_active = props->prop_values[i];
          crtc_active_found = true;
        }
        drmModeFreeProperty(p);
      }
    }
    drmModeFreeObjectProperties(props);
  }
  if (!crtc_active_found) {
    ihs::log::warn(
        "[DrmCompositor] pipe-check: CRTC.ACTIVE property not found");
  } else if (crtc_active != 1) {
    ihs::log::error(
        "[DrmCompositor] pipe-check: CRTC {} NOT active (ACTIVE={}) after "
        "modeset commit. The atomic commit reported success but the kernel "
        "did not activate the pipe — no PAGE_FLIP_EVENTs will fire.",
        crtc_id, crtc_active);
  } else {
    ihs::log::info("[DrmCompositor] pipe-check: CRTC {} ACTIVE=1", crtc_id);
  }

  // ── Primary plane FB_ID readback ──
  uint32_t primary_plane_id = 0;
  if (plane_registry_) {
    for (const auto* p : plane_registry_->for_crtc(out_.crtc_index())) {
      if (p->type == drm::planes::DRMPlaneType::PRIMARY) {
        primary_plane_id = p->id;
        break;
      }
    }
  }
  if (primary_plane_id != 0) {
    uint64_t primary_fb = 0;
    uint64_t primary_crtc = 0;
    bool fb_found = false;
    if (auto* props = drmModeObjectGetProperties(fd, primary_plane_id,
                                                 DRM_MODE_OBJECT_PLANE)) {
      for (uint32_t i = 0; i < props->count_props; ++i) {
        if (auto* p = drmModeGetProperty(fd, props->props[i])) {
          if (const std::string_view name(p->name); name == "FB_ID") {
            primary_fb = props->prop_values[i];
            fb_found = true;
          } else if (name == "CRTC_ID") {
            primary_crtc = props->prop_values[i];
          }
          drmModeFreeProperty(p);
        }
      }
      drmModeFreeObjectProperties(props);
    }
    if (!fb_found || primary_fb == 0) {
      ihs::log::error(
          "[DrmCompositor] pipe-check: primary plane {} has no FB_ID "
          "(found={}, value={}). Kernel silently accepted commit without "
          "binding a framebuffer — nothing to scan out.",
          primary_plane_id, fb_found, primary_fb);
    } else {
      ihs::log::info(
          "[DrmCompositor] pipe-check: primary plane {} FB_ID={} CRTC_ID={}",
          primary_plane_id, primary_fb, primary_crtc);
    }
  }

  // Two refresh periods, which the first frames need not wait for.  An earlier
  // check, if one is still running, is waited for by the assignment.
  const uint32_t vrefresh = out_.vrefresh() > 0 ? out_.vrefresh() : 60;
  try {
    vblank_check_ = std::async(std::launch::async, VerifyVblankAdvances, fd,
                               crtc_id, vrefresh);
  } catch (const std::system_error& e) {
    ihs::log::warn("[DrmCompositor] pipe-check: no thread ({}); skipping it",
                   e.what());
  }
}

// ─── PresentLayers (plane-allocator path) ────────────────────────────────

bool DrmCompositor::PresentView(const int64_t /*view_id*/,
                                const FlutterLayer** layers,
                                const size_t layer_count) {
  // The backend has already routed this view to this compositor's output. A
  // store of the compositor this one replaced (DetachFromCard) was drawn before
  // that: ack the frame unshown, the next one is drawn here.
  for (size_t i = 0; i < layer_count; ++i) {
    if (layers[i]->type == kFlutterLayerContentTypeBackingStore &&
        OwnerOf(layers[i]->backing_store) != this) {
      return true;
    }
  }
  return PresentLayers(layers, layer_count);
}

bool DrmCompositor::PresentLayers(const FlutterLayer** layers,
                                  const size_t layer_count) {
  presenting_ = {};
  // A page flip of the backend's own counts too: the GL fallback waits for it.
  const bool behind = flip_pending_.load(std::memory_order_acquire) ||
                      (drives_vsync_ &&
                       backend_->flip_pending_.load(std::memory_order_acquire));
  if (const uint64_t start = std::exchange(draw_start_ns_, 0); start != 0) {
    const uint64_t now = NsNow();
    presenting_ = {start, now, behind};
    last_draw_ns_ = now - start;
    last_draw_slow_ = layer_count == 1 &&
                      layers[0]->type == kFlutterLayerContentTypeBackingStore &&
                      last_draw_ns_ > backend_->RefreshPeriodNs();
  }
  EnsureGlCapsProbed();
  // Before the flush: one between the draws and the resolve makes the GPU write
  // the multisampled picture to memory and read it back.  And before any path
  // below scans a slot out or composites it.
  ResolveMsaaStores(layers, layer_count);
  if (behind) {
    // Skia only queues its draws.  Let the GPU have them now, not after the
    // wait for the frame ahead: it would sit idle, and the frame be taken for
    // one too slow to catch up with (RetireSceneFence).
    glFlush();
  }
  GovernQueue(layers, layer_count);
  // Before the scene lock, which the queue thread takes to commit.
  WaitForQueue();
  ShrinkAfterQueue();
  // Before the scene lock, which OnModeChanged takes itself. Left latched
  // while paused: the flip wait it does would not complete, and the resume's
  // modeset carries whichever mode is current by then.
  if (pending_mode_set_.load(std::memory_order_acquire) &&
      !paused_.load(std::memory_order_acquire)) {
    ApplyPendingOutputMode();
  }
  bool presented = false;
  {
    const std::lock_guard<std::mutex> lock(scene_mu_);
    presented = PresentLayersLocked(layers, layer_count);
  }
  AfterSceneUnlock();
  return presented;
}

bool DrmCompositor::PresentLayersLocked(const FlutterLayer** layers,
                                        const size_t layer_count) {
  // A present that stopped short of its commit left its target behind; this
  // one sets its own, or none (the GL fallback at depth 2 waits for no window).
  // Not commit_target_ns_: the previous flip may still be in flight, and is
  // judged against that.
  window_target_ns_ = 0;
  // A disposed platform view's GL imports, freed with this present's context
  // current. Freed on the platform thread instead, with no context, the
  // textures stayed, and the driver kept each one's dma-buf open.
  backend_->RunDeferredDestroys();
  // Session-pause gate. While inactive, any atomic commit returns
  // EACCES and any flip event never fires. Ack the frame to Flutter
  // (return true) without touching the kernel. The vsync baton stays
  // parked in the provider; the backend's OnSessionResumed drains it to
  // restart the pacer, after which the next Present does a full
  // re-modeset (plane_mode_set_ is cleared in OnResume).
  // Notes left by a present that returned without committing (a skipped
  // frame, a failed commit) belong to a frame that never reached the display.
  presentation_.Discard();
  if (paused_.load(std::memory_order_acquire) ||
      unplugged_.load(std::memory_order_acquire)) {
    return true;
  }
  // A revoked lease takes every output it held (#1008). Acked the same way:
  // no flip comes, so the vsync baton stays parked until it is reacquired.
  if (backend_->LeaseRevoked()) {
    return true;
  }

  // One-shot post-resume probe.
  if (!resume_pending_logged_ && !plane_mode_set_) {
    resume_pending_logged_ = true;
    ihs::log::info(
        "[DrmCompositor] PresentLayers entered post-resume; layer_count={} "
        "framed={} fallback_latched={}",
        layer_count, framed_, fallback_latched_);
  }

  backend_->MaybeCaptureSnapshot();
  ReleaseIdleMsaaTargets();
  // The path this present takes is settled from here; a latch to the GL
  // fallback during it shows from the next.
  PublishLatchLead();

  // Runtime latch: once an atomic commit fails irrecoverably we stay on
  // the GL path for the rest of the session. Keeps the user in a known-
  // working state without silent retries hammering the kernel.
  if (fallback_latched_ || !planes_available_) {
    return PresentViaGlFallback(layers, layer_count);
  }

  // A plane scans a store out as it is, with nowhere to draw the cursor.
  if (gl_cursor_ != nullptr && gl_cursor_->Showing()) {
    return PresentOwnComposite(layers, layer_count);
  }
#if BUILD_HUD
  // Nor the HUD, on an additional output.
  if (!drives_vsync_ && backend_->HudEnabled()) {
    return PresentOwnComposite(layers, layer_count);
  }
#endif

  // Framed configs use a dedicated primary-BG + overlay-content path
  // (see PresentFramed). Skips the drm-cxx Allocator's
  // composition-on-primary assumption that amdgpu DC rejects.
  if (framed_) {
    const bool refused = framed_direct_refused_;
    const bool presented = PresentFramed(layers, layer_count);
    return presented || refused == framed_direct_refused_
               ? presented
               : PresentFramed(layers, layer_count);
  }

#if BUILD_HUD
  // Nor on the primary: a direct scanout would leave the HUD out. A framed one
  // composites, and drew it above.
  if (backend_->HudEnabled()) {
    return PresentViaGlFallback(layers, layer_count);
  }
#endif

  // Zero-copy direct-overlay path (primary lacks REFLECT_Y): BG on the
  // primary, the single Flutter BS direct-scanned on a REFLECT_Y
  // overlay. Owns its own GL-fallback decision for multi-layer / PV
  // frames, same as the scene path below.
  if (direct_overlay_mode_) {
    return PresentDirectOverlay(layers, layer_count);
  }

  // Non-framed path: route every frame through the LayerScene.
  // PresentLayersViaScene owns the fallback decision —
  // returns true on a successful scene commit, false (after invoking
  // PresentViaGlFallback itself) when any layer would be Composited
  // (BS overflow), when the frame contains a platform view (not yet
  // wired into the scene path), or on commit failure that latches
  // fallback for the rest of the session. Also returns false on a
  // skip-frame condition (EACCES / pause race).
  if (scene_) {
    return PresentLayersViaScene(layers, layer_count);
  }

  // Profile fence post t0 (entry). Same wait/compose/commit/total
  // breakdown as PresentFramed; logs every kProfileWindow frames when
  // IVI_DRM_PROFILE=1.
  const bool profile = ProfileEnabled();
  const uint64_t t0 = profile ? NsNow() : 0;

  // Wait for any in-flight atomic commit before building the next frame.
  // Baton return is handled inside PageFlipHandler (vsync-locked) and
  // the first-frame path below, so no baton work is needed here.
  if (!WaitForPendingFlip()) {
    return PresentViaGlFallback(layers, layer_count);
  }
  // Made at bring-up, unless there was a scene then.
  if (!EnsureCompositionBuffers()) {
    fallback_latched_ = true;
    return PresentViaGlFallback(layers, layer_count);
  }
  WaitForRepaintWindow(LatchesPlatformViews(layers, layer_count));
  const uint64_t t1 = profile ? NsNow() : 0;

  // ── Build the drm-cxx Output with one Layer per Flutter layer ──

  drm::planes::Output output(out_.crtc_id(), comp_layer_);

  // Letterbox offsets: Flutter layers carry offsets in FB coordinates,
  // but planes land on CRTC coordinates. When the FB is smaller than the
  // mode (framed config), every plane rect shifts by the same centering
  // delta so Flutter still sees a (0,0)-origin surface.
  const uint32_t fb_w = out_.width();
  const uint32_t fb_h = out_.height();
  const uint32_t mode_w = out_.mode_width();
  const uint32_t mode_h = out_.mode_height();
  const int32_t letterbox_x = static_cast<int32_t>(mode_w - fb_w) / 2;
  const int32_t letterbox_y = static_cast<int32_t>(mode_h - fb_h) / 2;

  // Collect backing-store layers and add them as Output layers. Platform
  // views without a scanout-capable BO get folded into the composition
  // buffer (i.e., set_composited()).
  struct FrameLayer {
    const FlutterLayer* flutter;
    GbmBackingStore* store;   // non-null for backing-store layers
    drm::planes::Layer* drm;  // the matching drm-cxx Layer
  };
  std::vector<FrameLayer> frame_layers;
  frame_layers.reserve(layer_count);

  for (size_t i = 0; i < layer_count; ++i) {
    const FlutterLayer* fl = layers[i];
    if (!fl) {
      continue;
    }

    auto& drm_layer = output.add_layer();

    GbmBackingStore* store = nullptr;
    if (fl->type == kFlutterLayerContentTypeBackingStore && fl->backing_store) {
      if (const auto* baton =
              static_cast<StoreBaton*>(fl->backing_store->user_data)) {
        store = baton->store;
      }
    }

    // Direct-scanout requires a KMS framebuffer on the store's BO
    // AND a primary plane that can flip GL-rendered (bottom-up) bits
    // to scanout (top-down) — i.e. REFLECT_Y in its rotation
    // bitmask. Without that the BS would scan out upside-down, so
    // bail to composition where the GL compositor's sample-with-flip
    // already handles the orientation difference.
    if (store && EnsureDrmFbId(*store) && any_plane_supports_reflect_y_) {
      // PixelFormat + FbModifier are *static compatibility hints* the
      // allocator reads BEFORE running TEST_ONLY commits — without
      // them, `Layer::format()` returns nullopt and
      // `Allocator::is_compatible_static_screen` returns false for
      // every plane, so the allocator marks every layer as overflow
      // and we end up GL-compositing everything. See LayerScene's
      // equivalent path (third_party/drm-cxx/src/scene/layer_scene.cpp
      // ~line 942) — same hints, same reason.
      drm_layer.set_property(drm::planes::PropTag::PixelFormat, store->format)
          .set_property(drm::planes::PropTag::FbModifier,
                        gbm_bo_get_modifier(store->active().bo));
      // Flutter renders to the BS using GL's bottom-up NDC convention:
      // pixel rows live in memory with the visual bottom at the low
      // address. The composite path compensates by sampling with
      // flip_y=true into the comp BO before scanout. Direct-scanout
      // has no compose step, so we ask KMS to mirror the plane on the
      // way out (REFLECT_Y). amdgpu DC primary + overlay planes
      // support this; on a driver that doesn't, the allocator's
      // supports_rotation static screen rejects the layer and we fall
      // back to GL composition.
      constexpr uint64_t kReflectY = DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_Y;
      drm_layer.set_property("FB_ID", store->active().drm_fb_id)
          .set_property("CRTC_ID", out_.crtc_id())
          .set_property("CRTC_X",
                        static_cast<uint64_t>(
                            static_cast<int64_t>(fl->offset.x) + letterbox_x))
          .set_property("CRTC_Y",
                        static_cast<uint64_t>(
                            static_cast<int64_t>(fl->offset.y) + letterbox_y))
          .set_property("CRTC_W", static_cast<uint64_t>(fl->size.width))
          .set_property("CRTC_H", static_cast<uint64_t>(fl->size.height))
          .set_property("SRC_X", 0)
          .set_property("SRC_Y", 0)
          .set_property("SRC_W", static_cast<uint64_t>(store->width) << 16)
          .set_property("SRC_H", static_cast<uint64_t>(store->height) << 16)
          .set_property("rotation", kReflectY);
      // Skip explicit zpos: LayerScene deliberately omits it (line ~945
      // in layer_scene.cpp) because emitting zpos=N where N matches
      // primary's immutable zpos can mis-screen overlays. Letting the
      // allocator pick by plane class works better.
      drm_layer.set_content_type(i == 0 ? drm::planes::ContentType::UI
                                        : drm::planes::ContentType::Generic);
      // Diagnostic (under --debug-backend): track whether the BS BO
      // actually rotates between frames on direct-scanout. With
      // pool_size=3 every frame's bo differs from the last, so
      // unconditional logging would emit ~120 lines/s at 120 Hz.
      // Useful for confirming the pool is doing its job on a new
      // driver / config.
      if (backend_->cfg_.debug_backend) {
        static const gbm_bo* last_bo = nullptr;
        static int distinct_count = 0;
        const auto& s = store->active();
        if (s.bo != last_bo) {
          ++distinct_count;
          ihs::log::debug(
              "[DrmCompositor] direct-scanout bo cycle: bo={} fb_id={} "
              "(distinct={})",
              static_cast<const void*>(s.bo), s.drm_fb_id, distinct_count);
          last_bo = s.bo;
        }
      }
    } else {
      // Platform view or store without a KMS FB — must be composited.
      drm_layer.set_composited();
    }

    frame_layers.push_back({fl, store, &drm_layer});
  }

  // Composition layer on the primary plane. When the FB equals the CRTC
  // mode (no framing), this covers the full display at (0,0). When the
  // user requested a smaller size, the FB is centered on the CRTC and
  // pixels outside scan out as black — no extra FB or per-frame blit.
  // zpos must match the primary plane's legal range — on amdgpu the
  // primary plane has zpos=[2,2] (immutable), so a hardcoded zpos=0
  // here produces EINVAL on commit. primary_zpos_ is the value the
  // allocator already uses for the backing-store layer stack.
  auto& comp = comp_bufs_[comp_idx_];
  comp_layer_.set_property("FB_ID", comp.active().drm_fb_id)
      .set_property("CRTC_ID", out_.crtc_id())
      .set_property("CRTC_X", static_cast<uint64_t>(letterbox_x))
      .set_property("CRTC_Y", static_cast<uint64_t>(letterbox_y))
      .set_property("CRTC_W", fb_w)
      .set_property("CRTC_H", fb_h)
      .set_property("SRC_X", 0)
      .set_property("SRC_Y", 0)
      .set_property("SRC_W", static_cast<uint64_t>(fb_w) << 16)
      .set_property("SRC_H", static_cast<uint64_t>(fb_h) << 16)
      .set_property("zpos", primary_zpos_);

  // ── Run the allocator ──
  // ALLOW_MODESET is only needed on the first atomic commit (the kernel
  // needs to transition from the legacy saved CRTC / no-scanout state
  // into our atomic state). Subsequent commits are pure flips.

  const uint32_t test_flags =
      DRM_MODE_ATOMIC_TEST_ONLY |
      (plane_mode_set_ ? 0u : DRM_MODE_ATOMIC_ALLOW_MODESET);

  drm::AtomicRequest req(card_device());

  // First commit only: attach MODE_ID / ACTIVE / Connector.CRTC_ID so
  // the kernel actually activates the pipe. Plane-property writes alone
  // don't bring up the CRTC.
  if (!plane_mode_set_ && modeset_) {
    if (auto r = modeset_->attach(req); !r) {
      ihs::log::warn("[DrmCompositor] modeset attach: {}; falling back to GL",
                     r.error().message());
      return PresentViaGlFallback(layers, layer_count);
    }
  }

  auto result = allocator_->apply(output, req, test_flags);
  if (!result) {
    if (result.error() == std::errc::permission_denied) {
      // libseat pause race: kernel revoked master before pause_cb
      // toggled paused_. Skip the frame either way; warn only when
      // paused_ isn't set so an unexpected revoke remains visible.
      if (!paused_.load(std::memory_order_acquire)) {
        ihs::log::warn(
            "[DrmCompositor] allocator: master revoked (EACCES); skip frame");
      }
      return false;
    }
    ihs::log::warn("[DrmCompositor] allocator: {}; falling back to GL",
                   result.error().message());
    return PresentViaGlFallback(layers, layer_count);
  }
  if (backend_->cfg_.debug_backend) {
    ihs::log::info("[DrmCompositor] {} of {} layers on HW planes", *result,
                   frame_layers.size());
    for (size_t i = 0; i < frame_layers.size(); ++i) {
      const auto& fl = frame_layers[i];
      if (auto pid = fl.drm->assigned_plane_id()) {
        ihs::log::info(
            "[DrmCompositor]   layer {} → plane {} (fb_id={}, {}x{}, zpos={})",
            i, *pid, fl.store ? fl.store->active().drm_fb_id : 0,
            fl.store ? fl.store->width : 0, fl.store ? fl.store->height : 0,
            primary_zpos_ + i);
      } else if (fl.drm->needs_composition()) {
        ihs::log::info("[DrmCompositor]   layer {} → composition (overflow)",
                       i);
      } else {
        ihs::log::info("[DrmCompositor]   layer {} → unassigned?!", i);
      }
    }
    const auto comp_pid = comp_layer_.assigned_plane_id();
    ihs::log::info(
        "[DrmCompositor]   comp_layer → {} (fb_id={})",
        comp_pid ? std::to_string(*comp_pid) : std::string("<unassigned>"),
        comp.active().drm_fb_id);
  }

  // ── GL-composite layers that overflowed into the composition buffer ──
  //
  // Direct-scanout fast path: when the allocator placed every Flutter
  // layer on its own plane, there's nothing to composite — skip the
  // entire GL block (bind / clear / glFinish) and let the comp buffer
  // retain its prior content. It won't be scanned out: comp_layer is
  // either unassigned by the allocator, or assigned to primary and
  // covered by the per-layer scanout overlays above it. On a fullscreen
  // single-BS frame this cuts the per-Present GL cost from ~6ms to
  // ~0ms in local 2560x1440@240Hz measurements.
  bool needs_compositing = false;
  for (const auto& fl : frame_layers) {
    if (fl.drm->needs_composition()) {
      needs_compositing = true;
      break;
    }
  }

  bool any_composited = false;
  if (needs_compositing) {
    glBindFramebuffer(GL_FRAMEBUFFER, comp.fbo);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    for (auto& [flutter, store, drm] : frame_layers) {
      if (!drm->needs_composition()) {
        continue;
      }
      const bool blend = any_composited;
      if (store) {
        if (blend &&
            DrawPaintedStore(comp.fbo, static_cast<GLint>(out_.height()),
                             /*top_first=*/true, nullptr, *store, *flutter)) {
          continue;
        }
        CompositeLayerIntoFbo(comp.fbo, store->active().color_tex,
                              static_cast<GLsizei>(store->width),
                              static_cast<GLsizei>(store->height),
                              static_cast<GLint>(flutter->offset.x),
                              static_cast<GLint>(flutter->offset.y),
                              static_cast<GLsizei>(flutter->size.width),
                              static_cast<GLsizei>(flutter->size.height), blend,
                              /*flip_y=*/true);
        any_composited = true;
      } else if (flutter->type == kFlutterLayerContentTypePlatformView &&
                 flutter->platform_view) {
        std::shared_ptr<ICompositorSurface> surface_sp;
        {
          std::lock_guard<std::mutex> lock(surfaces_mu_);
          auto it = surfaces_.find(flutter->platform_view->identifier);
          if (it != surfaces_.end()) {
            surface_sp = it->second;
          }
        }
        if (surface_sp) {
          surface_sp->OnPresent(flutter);
          const auto first = SingleLayerTexture(*surface_sp);
          if (!IsWholeImage(first, *flutter)) {
            if (CompositeLayeredSurface(comp.fbo, surface_sp, flutter,
                                        /*fb_height=*/0,
                                        /*target_top_first=*/true, blend,
                                        first ? &*first : nullptr)) {
              any_composited = true;
            }
          } else if (const auto tex = first->name; tex != 0) {
            // See comp.fbo rationale in PresentFramed's platform-view
            // branch.
            const bool flip_y = !surface_sp->TextureIsTopFirst();
            CompositeLayerIntoFbo(
                comp.fbo, tex, surface_sp->GetGlTextureWidth(),
                surface_sp->GetGlTextureHeight(),
                static_cast<GLint>(flutter->offset.x),
                static_cast<GLint>(flutter->offset.y),
                static_cast<GLsizei>(flutter->size.width),
                static_cast<GLsizei>(flutter->size.height), blend, flip_y,
                surface_sp->TextureIsExternalOes());
            NoteGlComposited(surface_sp);
            any_composited = true;
          }
        }
      }
    }

#if BUILD_HUD
    // Composite the debug HUD on top of the frame. RenderHudTexture draws imgui
    // into its own offscreen texture (correct orientation, transparent bg) and
    // rebinds off comp.fbo; re-bind and blend it in with the same y-flip the
    // app layers use, since comp.fbo is KMS-inverted.
    if (const unsigned int hud_tex = backend_->RenderHudTexture(
            clock_view_id_, fb_w, fb_h, out_.vrefresh())) {
      glBindFramebuffer(GL_FRAMEBUFFER, comp.fbo);
      CompositeLayerIntoFbo(comp.fbo, hud_tex, static_cast<GLsizei>(fb_w),
                            static_cast<GLsizei>(fb_h), 0, 0,
                            static_cast<GLsizei>(fb_w),
                            static_cast<GLsizei>(fb_h), /*blend=*/true,
                            /*flip_y=*/true);
    }
#endif

    glFinish();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }

  // Explicit GPU↔display sync for the direct-scanout path. The GL
  // composite block above ends in glFinish (covers both Flutter's BS
  // writes and our composite), but direct-scanout skips composite
  // entirely. On drivers that don't insert implicit dma-fence on
  // commit (notably nvidia-drm), the kernel scans before Flutter's
  // writes have landed → visible artifacts. Hand the kernel an
  // IN_FENCE_FD that signals when Flutter's GPU work is done; the
  // kernel waits asynchronously rather than us stalling the
  // rasterizer thread.
  //
  // Fallback: if the EGL native-fence-sync extension isn't available,
  // glFinish here is the only option — same correctness, ~2 ms
  // synchronous stall.
  int in_fence_fd = -1;
  // RAII: close the dup'd fence FD on every exit path from this
  // function. The kernel takes its own reference during atomic_check,
  // so closing after the commit returns (success or failure) is safe.
  struct FenceFdCloser {
    int& fd;
    ~FenceFdCloser() {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    }
  } fence_closer{in_fence_fd};

  if (!needs_compositing) {
    if (has_native_fence_sync_) {
      glFlush();  // make sure pending GL work is queued for the fence
      EGLSyncKHR sync = eglCreateSyncKHR_(
          backend_->egl_display(), EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
      if (sync != EGL_NO_SYNC_KHR) {
        in_fence_fd =
            eglDupNativeFenceFDANDROID_(backend_->egl_display(), sync);
        eglDestroySyncKHR_(backend_->egl_display(), sync);
        if (in_fence_fd == EGL_NO_NATIVE_FENCE_FD_ANDROID) {
          in_fence_fd = -1;
        }
      }
    }
    if (in_fence_fd < 0) {
      // Extension missing, sync creation failed, or fence FD couldn't
      // be dup'd — fall back to synchronous GPU drain.
      glFinish();
    } else {
      // Attach the fence FD to every direct-scanout layer's plane.
      for (auto& [flutter, store, drm] : frame_layers) {
        if (store && any_plane_supports_reflect_y_ &&
            store->active().drm_fb_id != 0) {
          drm->set_property("IN_FENCE_FD", static_cast<uint64_t>(in_fence_fd));
        }
      }
    }
  }

  // ── Atomic commit ──
  // The test-only apply() above already populated `req` with all plane
  // property assignments. Commit it with the real flags — no need to
  // re-apply.

  if (backend_->cfg_.debug_backend) {
    backend_->flip_submit_ns_ = LibFlutterEngine->GetCurrentTime();
  }

  // Stage the HW cursor into this commit (rides the same flip; see
  // StageCursorInto). Its first plane-enable forces a blocking frame.
  //
  // Two-phase flags:
  //   First frame: blocking + ALLOW_MODESET, no PAGE_FLIP_EVENT. The
  //     kernel won't deliver a flip-event on a modeset transition on
  //     most drivers — the commit itself returning is our signal.
  //   Steady state: NONBLOCK + PAGE_FLIP_EVENT for vsync-locked flips.
  //     ALLOW_MODESET is not combined with NONBLOCK unless the driver
  //     has opted in via --drm-allow-nonblock-modeset.
  const bool was_first_commit_pre = !plane_mode_set_;
  // `blocking` also covers a cursor first-enable; `was_first_commit_pre`
  // stays "initial modeset" for the slot-pipeline bookkeeping below.
  const bool blocking = was_first_commit_pre || StageCursorInto(req);
  const uint32_t commit_flags =
      blocking ? DRM_MODE_ATOMIC_ALLOW_MODESET
               : (DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK);

  // Profile fence post: end of allocator + compose + req build, just
  // before the kernel-side commit.
  const uint64_t t2 = profile ? NsNow() : 0;

  // Arm before the ioctl: a NONBLOCK commit's event can be dispatched before
  // we get back here, and a latch raised afterwards is a latch for a flip
  // that already retired (#649). The arm disarms itself on every exit below
  // that does not reach SettleAtomicCommit.
  // Take this frame's slots into the release pipeline before the ioctl too,
  // for the same reason: a generation pushed after the event has already been
  // dispatched is popped one event late for the rest of the session, so every
  // slot frees a vblank late from then on. A blocking commit gets no event and
  // is settled after the fact below instead.
  std::vector<GbmBackingStore*> slot_stores;
  slot_stores.reserve(frame_layers.size());
  for (const auto& fl : frame_layers) {
    slot_stores.push_back(fl.store);
  }
  ScopedSlotPublish slots(*this, ActiveSlotsOf(slot_stores), !blocking);

  ScopedFlipArm arm(flip_pending_, backend_->vsync_, !blocking, drives_vsync_,
                    /*mirror_source_pending=*/false);
  ArmCommitTarget();
  // Staged before the ioctl for the same reason as the latch: an early
  // event reads atomic_serial_ to name what it showed.
  ScopedPresentation pres(*this, blocking);
  if (auto commit_ok = req.commit(commit_flags, static_cast<IFlipSink*>(this));
      !commit_ok) {
    if (commit_ok.error() == std::errc::permission_denied) {
      // EACCES race with libseat pause; warn only when paused_ hasn't
      // toggled yet so unexpected revokes still surface.
      if (!paused_.load(std::memory_order_acquire)) {
        ihs::log::warn(
            "[DrmCompositor] atomic commit: master revoked (EACCES); skip "
            "frame");
      }
      return false;
    }
    // Latch: stop trying planes for the rest of the session. One WARN
    // per latch so the failure is visible without flooding.
    ihs::log::warn(
        "[DrmCompositor] atomic commit failed ({}); latching GL fallback "
        "for remaining session",
        commit_ok.error().message());
    if (out_.width() != out_.mode_width() ||
        out_.height() != out_.mode_height()) {
      ihs::log::error(
          "[DrmCompositor] framed config ({}x{} on {}x{} mode) needs the "
          "atomic plane compositor; legacy fallback can't letterbox. Next "
          "Present will fail.",
          out_.width(), out_.height(), out_.mode_width(), out_.mode_height());
    }
    fallback_latched_ = true;
    arm.Abort();
    pres.Abort();
    slots.Abort();
    return PresentViaGlFallback(layers, layer_count);
  }

  SettleAtomicCommit(arm, blocking);
  pres.Commit();
  slots.Commit();
#if defined(UNIT_TEST)
  // The commit is in flight and the slot generation has (or has not, on the
  // pre-fix ordering) been published. A test blocks here until the completion
  // has been dispatched, to force the order that leaves the pipeline a
  // generation behind.
  if (on_commit_returned_) {
    on_commit_returned_();
  }
#endif
  // Only advance the comp-buffer double-buffer index if we actually
  // wrote to it this frame. Direct-scanout frames don't touch comp,
  // so the next frame can keep using the same comp_idx_ if it needs
  // composition again.
  if (any_composited) {
    comp_idx_ ^= 1;
  }
  output.mark_clean();

  // Rotate each Flutter BS pool that participated in this frame. The
  // commit handed the kernel each store's active slot's FB_ID; Flutter's
  // next render must target a *different* slot so we don't overwrite
  // content the kernel is still scanning out — the visible-flicker mode
  // on drivers that don't kernel-side hold the BO during scanout
  // (notably nvidia-drm).
  //
  // The choice is gated on Slot::State::Free, which the release pipeline
  // (in_flight_slots_ + scanning_slots_) maintains, so a slot is only reused
  // once the flip that displaced it has been handled. Round-robin order is
  // kept as the starting point and as the fallback when nothing is free --
  // at pool_size >= 3 that is safe on its own, because a slot is ~2 vblanks
  // old by the time the cycle returns to it.
  //
  // 3 is the minimum this rotate can serve, which is worth knowing before
  // anyone shrinks it for the GBM footprint. Measured, not reasoned: with a
  // pool of 2 the gate finds nothing free in the steady state, because the
  // rotate runs here -- right after the commit -- when one slot is scanning
  // out and the other is the one just committed, whose event has not arrived.
  // A pool of 2 needs the slot chosen lazily at the next render instead, once
  // that event has freed the other. That is a different change; this comment
  // is here so the next person does not read the gate as making 2 safe.
  //
  // Stores with pool_size == 1 (comp_bufs_, bg_store_) skip the rotate;
  // they're already multi-buffered at a higher level (comp_idx_) or
  // single-shot (bg_store_).
  std::vector<PendingRotation> rotations;
  ChooseNextSlots(slot_stores, rotations);
  // Only restore the default FBO when we actually rebound. Calling
  // glBindFramebuffer(0) unconditionally per frame triggered GL-driver
  // state-flush jitter under image-decode-heavy workloads on Tegra
  // (sustained 60 Hz lock degraded to 25 fps after ~9 s); gating on
  // any_rotated keeps the call out of the hot path when no Flutter BS
  // participated in this frame.
  const bool any_rotated = ApplyRotations(rotations);
  if (any_rotated) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }

  // Hand off committed slots to the release pipeline. The first commit
  // was blocking + ALLOW_MODESET, so no PAGE_FLIP_EVENT will fire —
  // promote the slots straight to "scanning" so the next event frees
  // them. Subsequent commits queue and the flip handler drains.
  // A blocking commit gets no PAGE_FLIP_EVENT, so nothing will ever pop its
  // generation off the deque: promote it straight to scanning and free
  // whatever it displaced. The nonblocking case was published before the
  // ioctl, so there is nothing to do for it here. Keyed on the commit being
  // blocking rather than on it being the first: a blocking cursor enable gets
  // no event either, and pushing its generation onto the deque left it there
  // for good.
  if (blocking && !slots.slots().empty()) {
    std::lock_guard<std::mutex> lock(slot_pipeline_mu_);
    for (auto& ref : scanning_slots_) {
      ref.store->pool[ref.slot_idx].state = GbmBackingStore::Slot::State::Free;
    }
    scanning_slots_ = slots.slots();
    for (auto& ref : scanning_slots_) {
      ref.store->pool[ref.slot_idx].state =
          GbmBackingStore::Slot::State::Pending;
    }
  }

  if (profile && profile_) {
    const uint64_t t3 = NsNow();
    const uint64_t wait_ns = t1 - t0;
    const uint64_t compose_ns = t2 - t1;
    const uint64_t commit_ns = t3 - t2;
    const uint64_t total_ns = t3 - t0;
    // PresentLayers doesn't run a TEST_ONLY probe in steady state; t3
    // is end-of-commit, "test" stays 0 in the summary.
    profile_->p.account(wait_ns, compose_ns, /*test=*/0, commit_ns, total_ns);
    // Per-frame slow-frame log: any frame whose total exceeds 1.5 ×
    // the vblank period missed its target (or got close enough that
    // the next miss is one cosmic-ray away). Print the breakdown so
    // it's obvious which stage spiked — wait/compose/commit. Cheap
    // because slow frames are rare by definition.
    const uint64_t period_ns =
        out_.vrefresh() > 0 ? 1000000000ULL / out_.vrefresh() : 16666667ULL;
    const uint64_t slow_threshold_ns = (period_ns * 3) / 2;
    if (total_ns > slow_threshold_ns) {
      ihs::log::info(
          "[DrmCompositor] slow frame: wait={:.2f}ms compose={:.2f}ms "
          "commit={:.2f}ms total={:.2f}ms (vblank budget {:.2f}ms)",
          static_cast<double>(wait_ns) / 1e6,
          static_cast<double>(compose_ns) / 1e6,
          static_cast<double>(commit_ns) / 1e6,
          static_cast<double>(total_ns) / 1e6,
          static_cast<double>(period_ns) / 1e6);
    }
    if (profile_->p.frames >= kProfileWindow) {
      const auto& s = profile_->p;
      const auto ms = [&](uint64_t ns_sum) {
        return static_cast<double>(ns_sum) /
               (static_cast<double>(s.frames) * 1e6);
      };
      const auto ms_max = [](uint64_t ns) {
        return static_cast<double>(ns) / 1e6;
      };
      // Debug, not info: repeats every window for the life of the process.
      ihs::log::debug(
          "[DrmCompositor] planes profile (n={}): "
          "wait={:.2f}ms (max {:.2f})  compose={:.2f}ms (max {:.2f})  "
          "commit={:.2f}ms (max {:.2f})  total={:.2f}ms (max {:.2f})",
          s.frames, ms(s.wait_sum_ns), ms_max(s.wait_max_ns),
          ms(s.compose_sum_ns), ms_max(s.compose_max_ns), ms(s.commit_sum_ns),
          ms_max(s.commit_max_ns), ms(s.total_sum_ns), ms_max(s.total_max_ns));
      profile_->p.reset();
    }
  }
  return true;
}

// ─── LayerScene-driven non-framed present path ───────────────────────────

bool DrmCompositor::PresentLayersViaScene(const FlutterLayer** layers,
                                          const size_t layer_count) {
  // Pause / fallback-latched / framed gates have already fired in
  // PresentLayers before dispatching here. Profile fences mirror the
  // legacy non-framed path so IVI_DRM_PROFILE output stays comparable.
  const bool queued = TryQueueFrame(layers, layer_count);
  DrainQueueWhenQuick(queued);
  if (queued) {
    return true;
  }
  const PlainFrame was_plain = std::exchange(plain_, {});
  const bool profile = ProfileEnabled();
  const uint64_t t0 = profile ? NsNow() : 0;

  if (!WaitForPendingFlip()) {
    return PresentViaGlFallback(layers, layer_count);
  }
  RetireSceneFence();
  WaitForRepaintWindow(LatchesPlatformViews(layers, layer_count),
                       /*scene_held=*/true);
  const uint64_t t1 = profile ? NsNow() : 0;

  // The previous frame's flip has now completed, so every platform-view buffer
  // displaced up to and including that frame is off the plane -- return them to
  // their producers here, one present after drm-cxx signaled the release. See
  // deferred_releases_.
  DrainDeferredScanoutReleases();
  // A flip that landed while this present held the scene left its displaced
  // buffers for whoever held it.
  if (displaced_pending_.load(std::memory_order_acquire)) {
    (void)ReleaseDisplacedLocked();
  }

  // Whether this frame can go on planes at all, decided before any frame is
  // taken from a producer or imported. A frame with more layers than the CRTC
  // has planes cannot -- on a SoC with a primary and nothing else that is every
  // frame with a platform view in it -- and neither, for a while, can one
  // shaped like a frame the allocator just turned down. Both go straight to
  // composition rather than paying for imports and a TEST_ONLY commit to be
  // told so again.
  auto [needed_planes, frame_shape] = FramePlaneDemand(layers, layer_count);
  // A frame whose bottom layer is a platform view also takes the primary for
  // the background (scene_bg_baton_).
  const FlutterLayer* bottom = nullptr;
  for (size_t i = 0; i < layer_count && bottom == nullptr; ++i) {
    bottom = layers[i];
  }
  if (bottom != nullptr &&
      bottom->type == kFlutterLayerContentTypePlatformView) {
    ++needed_planes;
  }
  const size_t plane_budget = PlaneBudget();
  if (needed_planes > plane_budget) {
    if (!plane_budget_exceeded_) {
      plane_budget_exceeded_ = true;
      ihs::log::info(
          "[DrmCompositor] {} layers for {} planes; compositing through GL "
          "(logged once until a frame fits)",
          needed_planes, plane_budget);
    }
    return PresentViaGlFallback(layers, layer_count);
  }
  plane_budget_exceeded_ = false;
  if (!scene_backoff_.ShouldTry(frame_shape)) {
    return PresentViaGlFallback(layers, layer_count);
  }
  // A translucent view is shown through its plane's "alpha". A plane without
  // one would show it opaque, so where any lacks it the frame is composited.
  // Checked before any view's frame is taken.
  //
  // A plane has no rounded corners at all, so a view whose rounded clip cuts
  // into it is composited too, as is one with a clip that is not a rect on
  // screen, or under a rotation, skew or perspective, which a plane cannot
  // turn to. A view turned by a multiple of 90 degrees or mirrored is still a
  // rect; its plane turns the buffer, where the plane can (the allocator
  // composites it where not).
  const bool all_alpha = plane_formats_.AllHaveAlpha();
  const double pixel_ratio = backend_->PresentPixelRatio();
  for (size_t i = 0; i < layer_count; ++i) {
    if (layers[i] == nullptr) {
      continue;
    }
    if ((!all_alpha && ihs::platform_view::OpacityOf(*layers[i]) < 1.0f) ||
        ihs::platform_view::RoundedClipOf(*layers[i]) ||
        ihs::platform_view::ClipShapesOf(*layers[i]) ||
        (ihs::platform_view::IsTransformed(*layers[i]) &&
         !ihs::platform_view::TurnedViewOf(*layers[i], pixel_ratio))) {
      return PresentViaGlFallback(layers, layer_count);
    }
  }

  // Walk the FlutterLayer[] in z-order (Flutter's convention: layer 0
  // is bottom). Sync scene_'s layer set against the current frame: add
  // new, update geometry/zpos on existing, remove any scene layer whose
  // tag didn't appear this frame. Backing stores are keyed by their
  // StoreBaton; platform views get one entry, and one scene layer, per layer
  // of the view, tagged by (surface, layer_id). A platform-view layer that
  // exports a dma-buf goes onto a KMS overlay plane via an
  // ExternalDmaBufPool; one that can't (GL-only, or no frame yet) drops the
  // whole frame to GL composition — the same all-or-nothing rule the
  // backing-store overflow uses below.
  struct FrameLayer {
    const FlutterLayer* flutter;
    StoreBaton* baton;                 // non-null for backing-store layers
    GbmBackingStore* store;            // non-null for backing-store layers
    void* pv_tag;                      // PV layer identity tag (null for BS)
    ICompositorSurface::Dmabuf pv_db;  // PV frame (valid when pv_tag != null)
    // Keeps the PV surface alive so the pool's OnBufferRelease (which calls
    // back into it) is safe even if the view is disposed this frame.
    std::shared_ptr<ICompositorSurface> pv_surface;
    size_t pv_index;      // which layer of the view, 0 = its bottom
    LayerPlane pv_place;  // where it lands
    uint32_t pv_fourcc;   // the format to scan out as (see OpaqueScanoutFourcc)
    uint16_t pv_alpha{0xFFFF};  // the view's opacity, as the plane's "alpha"
  };
  std::vector<FrameLayer> frame_layers;
  frame_layers.reserve(layer_count);

  // Per-frame prune keys — two tag spaces (BS batons, PV surface ptrs).
  std::vector<StoreBaton*> frame_batons;
  std::vector<void*> frame_pv_tags;
  frame_batons.reserve(layer_count);
  frame_pv_tags.reserve(layer_count);

  // The connector's HDR_OUTPUT_METADATA this present. Set below from the HDR
  // PVs that actually survive into the committed scene (reused or newly added)
  // -- NOT during the pre-scan, since a PV can still be pruned mid-frame (the
  // replace_source fallback), which would otherwise leave HDR signaled over SDR
  // content. The add/update loop walks bottom-to-top, so the topmost surviving
  // HDR PV wins. Left empty for SDR, which clears any prior HDR signaling.
  // Applied to the scene just before commit.
  std::optional<drm::display::HdrSourceMetadata> output_hdr;

  // GetDmabuf hands back an owned (dup'd) fd per platform view; close them on
  // every exit path (each GL-fallback return below, and the normal exit). The
  // pool's first-sight import dups again for the KMS framebuffer, so closing
  // after the frame is submitted is correct.
  //
  // The acquire fence too: drm::sync::SyncFence::import_fd (used by the pool
  // submit below) DUPS the fd rather than taking ownership, so this original
  // is always ours to close. Also covers the paths where the source failed to
  // build.
  struct PvFdCloser {
    std::vector<FrameLayer>& fls;
    ~PvFdCloser() {
      for (auto& fl : fls) {
        if (fl.pv_tag != nullptr) {
          CloseDmabufFds(&fl.pv_db);
        }
      }
    }
  } pv_fd_closer{frame_layers};

  for (size_t i = 0; i < layer_count; ++i) {
    const FlutterLayer* fl = layers[i];
    if (!fl) {
      continue;
    }
    if (fl->type == kFlutterLayerContentTypeBackingStore && fl->backing_store) {
      auto* baton = static_cast<StoreBaton*>(fl->backing_store->user_data);
      if (!baton || !baton->store) {
        continue;
      }
      frame_layers.push_back(
          {fl, baton, baton->store, nullptr, {}, nullptr, 0, {}, 0});
      frame_batons.push_back(baton);
    } else if (fl->type == kFlutterLayerContentTypePlatformView &&
               fl->platform_view) {
      std::shared_ptr<ICompositorSurface> surface;
      {
        const std::lock_guard<std::mutex> lock(surfaces_mu_);
        if (auto it = surfaces_.find(fl->platform_view->identifier);
            it != surfaces_.end()) {
          surface = it->second;
        }
      }
      if (!surface) {
        // No registered surface for this view id this frame — nothing to
        // place; fall back so the frame stays well-formed.
        return PresentViaGlFallback(layers, layer_count);
      }
      // The producer renders at this size; feed it the laid-out extent
      // before pulling its frame (the create/resize channel may not have
      // reached it yet). The laid-out extent, not the drawn one: a view under
      // a scale keeps its buffer size and the plane scales it, so a scale
      // animation does not resize the producer every frame.
      const FlutterSize content =
          ihs::platform_view::ContentSize(*fl, backend_->PresentPixelRatio());
      surface->OnResize(static_cast<int32_t>(content.width),
                        static_cast<int32_t>(content.height));
      RetireScanoutKeys(*surface);
      // A turned or mirrored view covers a rect of its own, not the one the
      // engine gives its layer: under a quarter turn its width and height
      // swap.
      const std::optional<ihs::platform_view::TurnedView> turned =
          ihs::platform_view::TurnedViewOf(*fl, pixel_ratio);
      const RectI view_rect =
          turned ? turned->rect
                 : RectI{static_cast<int32_t>(fl->offset.x),
                         static_cast<int32_t>(fl->offset.y),
                         static_cast<int32_t>(fl->size.width),
                         static_cast<int32_t>(fl->size.height)};
      // Each layer's plane is cropped to the view's clip, and shown at the
      // view's opacity.
      const std::optional<RectI> clip =
          turned ? turned->clip : ihs::platform_view::ClipRectOf(*fl);
      const auto pv_alpha = static_cast<uint16_t>(std::lround(
          static_cast<double>(ihs::platform_view::OpacityOf(*fl)) * 0xFFFF));
      // One scene layer per layer of the view, bottom to top, each on a plane
      // of its own.
      const size_t pv_layer_count = surface->GetLayerCount();
      for (size_t li = 0; li < pv_layer_count; ++li) {
        // Pull this present's dma-buf for every layer, new or reused: a
        // per-frame producer (a decoder, a camera) hands a fresh buffer each
        // present, and the reuse path in the add loop swaps it in via
        // replace_source. The offer is deliver-once (keyed on the producer's
        // submit_seq), so on a present with no new frame the layer keeps its
        // current source. find_by_identity_tag reflects last frame's layers;
        // this layer survives the prune and the add loop finds it.
        ICompositorSurface::LayerDmabuf ld{};
        const auto db_state = surface->GetLayerDmabuf(li, &ld);
        const bool have_db =
            db_state == ICompositorSurface::DmabufState::kFrame;
        void* tag = pv_layer_tags_.Get(surface.get(), ld.layer_id);
        auto* scene_layer = scene_->find_by_identity_tag(tag);
        const bool is_new = scene_layer == nullptr;
        // A reused layer with new content that cannot be scanned out. Holding
        // the plane here -- which is what a bare "no dma-buf" answer used to
        // mean -- freezes the layer on its last scannable frame while the
        // producer goes on emitting content the plane path cannot carry (a
        // format switch, or a producer that moved to a GL-only surface).
        // Composite the frame through GL instead; the layer returns to its
        // plane on the next frame the plane can take.
        //
        // Only for a reused layer: an is_new one has nothing latched in the
        // scene to go stale, and the branch below deliberately keeps a
        // not-yet-ready producer on the plane path to avoid startup flicker.
        if (!is_new &&
            db_state == ICompositorSurface::DmabufState::kNotScanoutCapable) {
          // Rare by construction -- a producer that submits a frame the plane
          // path cannot carry. Log it: without this the fallback is
          // indistinguishable from any other GL present, and this branch is
          // the one a producer-side regression would silently stop reaching.
          ihs::log::debug(
              "[DrmCompositor] pv {} layer {}: new frame is not "
              "scanout-capable; compositing this present through GL",
              static_cast<const void*>(surface.get()), ld.layer_id);
          return PresentViaGlFallback(layers, layer_count);
        }
        if (is_new && !have_db) {
          // New layer with no dma-buf to place this present.
          //
          // On a plane-capable target (planes_available_) this is a dma-buf
          // producer -- a decoder/camera -- that just hasn't delivered its
          // first frame, or is momentarily between frames while its layer is
          // not yet in the scene. Such a producer also exposes a GL-fallback
          // texture, so a GetGlTextureName()!=0 test can't tell it apart from a
          // genuine GL-only surface -- but routing the whole frame through GL
          // here would flip the primary via GL on every such present until a
          // buffer lands: the startup flicker. Skip the not-ready layer and
          // keep the frame on the plane/scene path; its plane lights up once a
          // frame is offered. Nothing is latched in the scene for an is_new
          // layer, so skipping it turns no plane off (the prune runs over this
          // frame's tags only).
          //
          // With no overlay planes (e.g. software vkms) GL composition of the
          // surface's texture is the only way to show it, so fall back.
          //
          // Unless the view has shown content before. Then this is not a
          // producer waiting to start, it is an idle one whose last frame was
          // consumed -- by a GL fallback, or by an import that failed after the
          // frame had been handed over. Skipping it there blanks the view
          // until the producer submits again, which for a static producer is
          // never, so composite what it already has.
          if (planes_available_ && !surface->HasContent()) {
            continue;
          }
          // What it already has, and only that. The composite waits for the
          // flip and the repaint window first, and a frame the producer
          // submits meanwhile belongs to the present it nudged. Importing it
          // here leaves that present no new frame either, and so on: every
          // present composited, none on a plane.
          //
          // Unless it keeps happening. With several views, one is all but
          // always between frames, so the frame never reaches a plane and
          // the held views show every frame twice. Back off then, and
          // composite each view's newest frame until the plane path is
          // tried again.
          if (++scene_hold_streak_ >= kSceneHoldLimit) {
            scene_hold_streak_ = 0;
            scene_backoff_.Rejected(frame_shape);
            return PresentViaGlFallback(layers, layer_count);
          }
          surface->HoldGlFrames(true);
          const bool presented = PresentViaGlFallback(layers, layer_count);
          surface->HoldGlFrames(false);
          return presented;
        }
        ICompositorSurface::Dmabuf& db = ld.dmabuf;
        // A new frame no plane scans out in its format goes to composition;
        // tell the producer which formats would not (or that its fits). Not a
        // bottom-up frame: no format puts that on a plane.
        const uint32_t scan_fourcc =
            ld.geometry.opaque ? OpaqueScanoutFourcc(db.fourcc) : db.fourcc;
        if (have_db && !db.bottom_up) {
          plane_formats_.Hint(surface->GetPresentationSink().get(), ld.layer_id,
                              scan_fourcc, db.modifier);
        }
        // No plane scans this buffer out, so a KMS pool gains nothing -- and
        // its import may be refused outright (vc4 takes no Broadcom UIF FB),
        // which leaves the layer with no frame at all: neither on a plane nor
        // composited. Hand it back and composite. A bottom-up frame goes the
        // same way: a plane would show it upside down, and reflecting it is
        // not something every display controller does safely. Nor is a buffer
        // the display would not read as the producer writes it (see
        // ScanoutMemory).
        if (have_db &&
            (db.bottom_up || !plane_formats_.Scans(scan_fourcc, db.modifier) ||
             !scanout_memory_.Scans(db))) {
          surface->OnScanoutRelease(db.buffer_id);
          CloseDmabufFds(&db);
          return PresentViaGlFallback(layers, layer_count);
        }
        // The buffer's extent: the new frame's, else what the surface reports
        // for the frame on the plane, else the pool's (a surface that does not
        // report it).
        uint32_t buf_w = have_db ? db.width : ld.buffer_width;
        uint32_t buf_h = have_db ? db.height : ld.buffer_height;
        if ((buf_w == 0 || buf_h == 0) && scene_layer != nullptr) {
          if (const auto* pool = dynamic_cast<drm::scene::ExternalDmaBufPool*>(
                  &scene_layer->source())) {
            buf_w = pool->format().width;
            buf_h = pool->format().height;
          }
        }
        if (buf_w == 0 || buf_h == 0) {
          // A frame with no extent cannot be imported, let alone placed.
          // Hand it back -- it will never reach a plane -- and composite.
          if (have_db) {
            surface->OnScanoutRelease(db.buffer_id);
            CloseDmabufFds(&db);
          }
          return PresentViaGlFallback(layers, layer_count);
        }
        LayerPlane place;
        if (!PlaceLayerOnPlane(
                ld.geometry.src,
                turned ? ihs::platform_view::TurnedLayerDst(*turned,
                                                            ld.geometry.dst)
                       : ld.geometry.dst,
                turned ? ComposeTurn(ld.geometry.transform, turned->turn)
                       : ld.geometry.transform,
                buf_w, buf_h, view_rect, &place, clip ? &*clip : nullptr)) {
          // Nothing of it shows. It takes no plane this present (a reused
          // layer is pruned below), and a frame it was handed goes straight
          // back: it will never be scanned out.
          if (have_db) {
            surface->OnScanoutRelease(db.buffer_id);
            CloseDmabufFds(&db);
          }
          continue;
        }
        const uint32_t fourcc =
            have_db ? (ld.geometry.opaque ? OpaqueScanoutFourcc(db.fourcc)
                                          : db.fourcc)
                    : 0;
        frame_layers.push_back({fl, nullptr, nullptr, tag, db, surface, li,
                                place, fourcc, pv_alpha});
        frame_pv_tags.push_back(tag);
      }
    }
  }

  // Every view had a frame to place, or none needed one.
  scene_hold_streak_ = 0;

  // No backing store under the platform views: the background goes under
  // them, on the primary, as the frame's bottom (UI) layer.
  if (!frame_layers.empty() && frame_layers.front().pv_tag != nullptr) {
    if (!EnsureBgStore(out_.resolved().primary_format, "scene")) {
      return PresentViaGlFallback(layers, layer_count);
    }
    if (!scene_bg_baton_.scene_source &&
        scene_->find_by_identity_tag(&scene_bg_baton_) == nullptr) {
      // Made again after a frame with a backing store pruned the last one.
      scene_bg_baton_.scene_source =
          std::make_unique<GbmBackingStoreLayerSource>(
              &bg_store_,
              [this](GbmBackingStore& s) { return EnsureDrmFbId(s); });
    }
    scene_bg_layer_.struct_size = sizeof(FlutterLayer);
    scene_bg_layer_.type = kFlutterLayerContentTypeBackingStore;
    scene_bg_layer_.offset = FlutterPoint{0.0, 0.0};
    scene_bg_layer_.size = FlutterSize{static_cast<double>(out_.mode_width()),
                                       static_cast<double>(out_.mode_height())};
    frame_layers.insert(frame_layers.begin(), {&scene_bg_layer_,
                                               &scene_bg_baton_,
                                               &bg_store_,
                                               nullptr,
                                               {},
                                               nullptr,
                                               0,
                                               {},
                                               0});
    frame_batons.push_back(&scene_bg_baton_);
  }

  // One backing store alone keeps one layer, whichever store it is.  A layer of
  // its own for each would be new to the scene whenever Flutter presents
  // another one, and have the planes searched and tested again.  The frame
  // queue goes on with it too.
  const bool lone = layer_count == 1 && frame_layers.size() == 1 &&
                    frame_layers[0].store != nullptr;
  if (lone) {
    if (!lone_baton_.scene_source &&
        scene_->find_by_identity_tag(&lone_baton_) == nullptr) {
      auto source = std::make_unique<GbmBackingStoreLayerSource>(
          frame_layers[0].store,
          [this](GbmBackingStore& s) { return EnsureDrmFbId(s); });
      lone_source_ = source.get();
      lone_baton_.scene_source = std::move(source);
    }
    lone_source_->Retarget(frame_layers[0].store);
    frame_layers[0].baton = &lone_baton_;
    frame_batons[0] = &lone_baton_;
  }

  // Prune scene layers whose tag is not in this frame's set. The scene
  // retains layers across commits; without this a layer for a store /
  // view Flutter dropped from its tree (without collecting it yet) would
  // still be acquired by the next commit with stale geometry. Two tag
  // spaces (BS batons, PV surface ptrs), so the prune runs over both.
  const auto prune = [&](auto& tags, const auto& present) -> int {
    int pruned = 0;
    for (auto it = tags.begin(); it != tags.end();) {
      const bool still_present =
          std::find(present.begin(), present.end(), *it) != present.end();
      if (!still_present) {
        if (auto* layer =
                scene_->find_by_identity_tag(static_cast<void*>(*it))) {
          scene_->remove_layer(layer->handle());
        }
        it = tags.erase(it);
        ++pruned;
      } else {
        ++it;
      }
    }
    return pruned;
  };
  const int bs_pruned = prune(scene_layer_batons_, frame_batons);
  // Not const: the add loop below may remove another PV layer mid-frame (a
  // geometry change under a fixed-generation pool), which is also a plane-
  // topology change and must feed the blocking-modeset decision at commit time.
  int pv_pruned = prune(scene_pv_tags_, frame_pv_tags);
  // Every tag still in the scene is in this frame, so the rest -- layers
  // pruned just now, and ones made for a layer that was skipped -- can go.
  pv_layer_tags_.RetainOnly(frame_pv_tags);
  // A pruned PV's layer (removed above) carries its ExternalDmaBufPool into the
  // scene's source-retire ring; the scene release_with_fence()es the pool's
  // in-flight buffer as it retires, firing OnBufferRelease back to the
  // producer. So there is no separate scanout history to drain here.

  // Add new layers; update geometry/zpos on existing ones. dst_rect is
  // in CRTC coordinates; the non-framed path has no letterbox so
  // FlutterLayer.offset is already CRTC-relative.
  //
  // z_index is each engaged layer's position in frame_layers, which is built
  // in Flutter's layer order — so it preserves the relative z-order (any
  // skipped null/unsupported layers just compact the numbering, which is fine:
  // only relative order matters for stacking).
  // Every non-primary layer (backing stores AND platform views) gets an
  // explicit plane zpos so the whole overlay stack shares one Flutter-order
  // scheme (leaving BS overlays unset let them float in z relative to the
  // PVs). The zpos is primary_zpos_ + z_index, NOT the raw index: on drivers
  // where the primary plane's zpos is not 0 (e.g. amdgpu primary zpos=2), a
  // raw zpos=1 would sit below the primary and invert stacking. The first
  // layer (z_index 0, the UI/primary backing store) is left unset — it lands
  // on the primary plane, whose zpos is immutable on some drivers.
  int bs_reused = 0, bs_new = 0, pv_reused = 0, pv_new = 0;
  int z_index = -1;
  // Hand a freshly-delivered platform-view frame to its pool. The pool imports
  // each decoder ring slot (keyed by buffer_id) once and reuses the cached
  // fb_id on every recycle, so there is no per-frame AddFB2 and no
  // deduped-GEM-handle double-close. The producer's acquire fence (if any)
  // rides submit; the pool's OnBufferRelease returns each buffer_id to the
  // producer when it leaves scanout. import_fd / the pool's dup keep our fds
  // valid, so PvFdCloser still closes the originals at scope exit.
  //
  // The pool key is the buffer's ScanoutKey, not its bare id: a producer may
  // retire an id and submit it again for new memory, which must be imported
  // afresh rather than scanned out through the old framebuffer. Returns false
  // when KMS will not take the buffer.
  const auto submit_pv_pool = [](drm::scene::ExternalDmaBufPool* pool,
                                 const ICompositorSurface::Dmabuf& db) -> bool {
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
            "[DrmCompositor] pv acquire-fence import failed ({}); implicit "
            "sync this frame",
            f.error().message());
      }
    }
    auto taken = pool->submit(
        ICompositorSurface::ScanoutKey(db.buffer_id, db.generation),
        drm::span<const drm::scene::ExternalPlaneInfo>(planes.data(), np),
        std::move(acquire));
    // A retired key only holds the last frame this present; anything else is a
    // buffer KMS will not take. A caller backs the plane path off then, as for
    // a frame the allocator turned down: the next import of that producer's
    // buffers is refused the same way, and each attempt takes the view's
    // frame and hands it back before the frame is composited after all.
    if (!taken &&
        taken.error() !=
            std::make_error_code(std::errc::resource_unavailable_try_again)) {
      ihs::log::debug("[DrmCompositor] pv buffer {} not imported: {}",
                      db.buffer_id, taken.error().message());
      return false;
    }
    return true;
  };
  // Stand up a fresh ExternalDmaBufPool for a PV layer's decoder ring at the
  // frame's geometry, scanning it out as @p fourcc. Used both on first sight
  // and when a live PV's buffer geometry changes (swapped in place via
  // replace_source). The deferred on_release holds a displaced buffer until the
  // next present's flip completes, then returns it to the producer (see
  // deferred_releases_).
  const auto make_pv_pool = [this](
                                const ICompositorSurface::Dmabuf& db,
                                const uint32_t fourcc,
                                std::shared_ptr<ICompositorSurface> surface) {
    drm::scene::ExternalDmaBufPool::Options opts{};
    opts.on_release = [this, surface = std::move(surface)](
                          std::uintptr_t key,
                          std::optional<drm::sync::SyncFence> release_fence) {
      if (!surface) {
        return;
      }
      // Carry the fence through with the release rather than dropping it. The
      // scene only produces one where the CRTC advertises OUT_FENCE_PTR, and
      // cfg.explicit_sync=no means the user asked for implicit sync, so honor
      // that by discarding it here -- nothing else reads that knob today.
      drm::sync::SyncFence fence;
      if (release_fence.has_value() && out_.resolved().explicit_sync) {
        fence = std::move(*release_fence);
      }
      const std::scoped_lock lock(deferred_releases_mu_);
      deferred_releases_.push_back(
          {surface, key, std::move(fence), /*from_plane=*/true});
    };
    return drm::scene::ExternalDmaBufPool::create(card_device(), db.width,
                                                  db.height, fourcc,
                                                  db.modifier, std::move(opts));
  };
  for (auto& fl : frame_layers) {
    ++z_index;
    const bool is_ui = (z_index == 0);
    const int overlay_zpos = static_cast<int>(primary_zpos_) + z_index;
    drm::scene::Rect dst_rect{
        static_cast<int32_t>(fl.flutter->offset.x),
        static_cast<int32_t>(fl.flutter->offset.y),
        static_cast<uint32_t>(fl.flutter->size.width),
        static_cast<uint32_t>(fl.flutter->size.height),
    };

    if (fl.pv_tag == nullptr) {
      // ── Backing store: hand the pre-built scene_source to the scene ──
      if (auto* layer = scene_->find_by_identity_tag(fl.baton)) {
        layer->set_dst_rect_if_changed(dst_rect);
        if (!is_ui) {
          layer->set_zpos_if_changed(overlay_zpos);
        }
        ++bs_reused;
        continue;
      }
      ++bs_new;
      // CreateBackingStore pre-built the scene_source; nullptr would only
      // happen if the store predated scene_ construction, which can't
      // happen on the non-framed path (scene_ is built before any Present).
      if (!fl.baton->scene_source) {
        ihs::log::warn(
            "[DrmCompositor] LayerScene: baton lacks scene_source; routing "
            "frame through GL fallback");
        return PresentViaGlFallback(layers, layer_count);
      }
      drm::scene::LayerDesc desc{};
      desc.source = std::move(fl.baton->scene_source);
      desc.display.dst_rect = dst_rect;
      desc.display.rotation = DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_Y;
      // Non-UI backing stores get a Flutter-order zpos too, matching the PVs.
      if (!is_ui) {
        desc.display.zpos = overlay_zpos;
      }
      desc.content_type = is_ui ? drm::planes::ContentType::UI
                                : drm::planes::ContentType::Generic;
      desc.identity_tag = fl.baton;
      auto handle = scene_->add_layer(std::move(desc));
      if (!handle) {
        ihs::log::warn("[DrmCompositor] LayerScene::add_layer (bs): {}",
                       handle.error().message());
        return PresentViaGlFallback(layers, layer_count);
      }
      scene_layer_batons_.push_back(fl.baton);
    } else {
      // ── Platform view: wrap the dma-buf as a scene buffer source ──
      // One layer of the view: its own crop, place and rotation within it.
      const LayerPlane& place = fl.pv_place;
      const drm::scene::Rect pv_dst{place.dst.x, place.dst.y,
                                    static_cast<uint32_t>(place.dst.w),
                                    static_cast<uint32_t>(place.dst.h)};
      const drm::scene::FixedRect pv_src{place.src.x, place.src.y, place.src.w,
                                         place.src.h};
      // The view's HDR state is its video's, which is its bottom layer.
      const bool pv_drives_hdr = fl.pv_index == 0;
      if (auto* layer = scene_->find_by_identity_tag(fl.pv_tag)) {
        // Reused layer: the pool created on first sight owns this PV's imports.
        // Submit this frame's buffer_id; the pool reuses the cached fb_id when
        // the decoder recycles a ring slot (no re-import, no double-close) and
        // returns each buffer to the producer via OnBufferRelease when it
        // leaves scanout -- so there is no RecordPvScanout / depth-history
        // here.
        const auto& db = fl.pv_db;
        // GetDmabuf is deliver-once: a valid descriptor here means a fresh
        // frame this present. When it's empty (fd < 0 — the producer had no new
        // frame), don't submit; the pool holds the last buffer until the next
        // arrives.
        if (db.fd[0] >= 0 && db.plane_count > 0) {
          auto* pool =
              dynamic_cast<drm::scene::ExternalDmaBufPool*>(&layer->source());
          if (pool != nullptr && pool->format().width == db.width &&
              pool->format().height == db.height &&
              pool->format().drm_fourcc == fl.pv_fourcc &&
              pool->format().modifier == db.modifier) {
            if (!submit_pv_pool(pool, db)) {
              if (fl.pv_surface) {
                fl.pv_surface->OnScanoutRelease(db.buffer_id);
              }
              scene_backoff_.Rejected(frame_shape);
              return PresentViaGlFallback(layers, layer_count);
            }
            if (fl.pv_surface) {
              fl.pv_surface->AckDmabufScanout(db.buffer_id);
            }
          } else {
            // The source isn't our pool, or the frame's buffer geometry changed
            // -- a real ABR rendition switch, or subpixel resize jitter on the
            // box demo. Swap the source in place with a fresh pool at the new
            // geometry (replace_source) rather than pruning + re-adding next
            // present: the layer keeps its plane assignment, geometry, and
            // HDR/Colorspace signaling, so there is no gap frame (which blinks
            // the view and toggles the connector's auto-derived HDR/Colorspace)
            // and no per-jitter modeset. The displaced pool is retired by the
            // scene as its in-flight buffers drain.
            bool swapped = false;
            if (auto new_pool = make_pv_pool(db, fl.pv_fourcc, fl.pv_surface);
                new_pool) {
              auto* np_raw = new_pool.value().get();
              if (scene_->replace_source(layer->handle(),
                                         std::move(new_pool.value()))) {
                if (!submit_pv_pool(np_raw, db)) {
                  if (fl.pv_surface) {
                    fl.pv_surface->OnScanoutRelease(db.buffer_id);
                  }
                  scene_backoff_.Rejected(frame_shape);
                  return PresentViaGlFallback(layers, layer_count);
                }
                if (fl.pv_surface) {
                  fl.pv_surface->AckDmabufScanout(db.buffer_id);
                }
                swapped = true;
              }
            }
            if (!swapped) {
              // Pool-create / replace failed: fall back to prune + re-add. This
              // removes the plane (a topology change), so the frame takes the
              // blocking ALLOW_MODESET commit below rather than a NONBLOCK one
              // that could hit a transient EBUSY.
              scene_->remove_layer(layer->handle());
              scene_pv_tags_.erase(std::remove(scene_pv_tags_.begin(),
                                               scene_pv_tags_.end(), fl.pv_tag),
                                   scene_pv_tags_.end());
              // Not on screen this present, so not reported as presented.
              fl.pv_db.frame = 0;
              // Neither acked nor released: the frame never reached a plane,
              // so leave it outstanding and the next present re-offers it.
              // That present sees no scene layer for this view, so it takes
              // the first-sight path, which builds a fresh pool -- and which
              // releases the buffer and composites through GL if it fails too.
              // So the retry is bounded at one without a counter here.
              ++pv_pruned;
              continue;
            }
          }
        }
        layer->set_src_rect_fixed_if_changed(pv_src);
        layer->set_dst_rect_if_changed(pv_dst);
        layer->set_rotation_if_changed(place.rotation);
        layer->set_zpos_if_changed(overlay_zpos);  // restack on reorder
        // Only once the view has faded: an opaque view's commits stay as they
        // were. After that, every change, back to opaque included.
        if (fl.pv_alpha != 0xFFFF || layer->alpha_was_explicitly_set()) {
          layer->set_alpha_if_changed(fl.pv_alpha);
        }
        // This PV survives into the committed scene, so it drives the
        // connector's HDR_OUTPUT_METADATA (persisted metadata, steady across
        // reuse presents). A PV pruned above (replace_source fallback) never
        // reaches here, so it can't signal HDR over content it isn't showing.
        ICompositorSurface::Dmabuf::HdrMetadata reused_hdr{};
        if (pv_drives_hdr && fl.pv_surface &&
            fl.pv_surface->GetHdrMetadata(&reused_hdr)) {
          output_hdr = ToHdrSourceMetadata(reused_hdr);
        }
        ++pv_reused;
        continue;
      }
      ++pv_new;
      const auto& db = fl.pv_db;
      // First sight of this platform view: stand up a persistent pool for its
      // decoder ring. Each ring slot (keyed by buffer_id) is imported once and
      // its fb_id reused on every recycle -- the drm-cxx tool built for a
      // rotating V4L2/MPP producer. OnBufferRelease returns each buffer to the
      // producer when it leaves scanout, which drives the ihs_pv release path.
      // The retained surface shared_ptr keeps the view alive across a release
      // even if it is concurrently disposed.
      // First sight: stand up the pool at this frame's geometry (deferred
      // release holds a displaced buffer until the next present's flip; see
      // deferred_releases_).
      auto pool = make_pv_pool(db, fl.pv_fourcc, fl.pv_surface);
      if (!pool) {
        ihs::log::warn(
            "[DrmCompositor] ExternalDmaBufPool::create (pv): {}; routing "
            "through GL fallback",
            pool.error().message());
        // GetDmabuf already delivered this frame, so it won't be superseded and
        // no pool exists to fire OnScanoutRelease -- release it here or the
        // producer blocks forever waiting to reuse the slot.
        if (fl.pv_surface) {
          fl.pv_surface->OnScanoutRelease(db.buffer_id);
        }
        scene_backoff_.Rejected(frame_shape);
        return PresentViaGlFallback(layers, layer_count);
      }
      auto* pool_raw = pool.value().get();
      // Import the first frame before the layer joins the scene: a refused
      // import would otherwise leave a layer with nothing to acquire.
      if (!submit_pv_pool(pool_raw, db)) {
        if (fl.pv_surface) {
          fl.pv_surface->OnScanoutRelease(db.buffer_id);
        }
        scene_backoff_.Rejected(frame_shape);
        return PresentViaGlFallback(layers, layer_count);
      }
      drm::scene::LayerDesc desc{};
      desc.source = std::move(pool.value());
      desc.display.src_rect_fixed = pv_src;
      desc.display.dst_rect = pv_dst;
      // Producer hands scanout-oriented (top-down) pixels — no REFLECT_Y,
      // unlike GL backing stores -- so the only rotation is the layer's own.
      desc.display.rotation = place.rotation;
      desc.display.zpos = overlay_zpos;
      // YUV video: hint the allocator toward a YUV-capable overlay and set the
      // plane's YCbCr->RGB CSC from the frame's colorimetry. RGB stays Generic
      // and leaves the CSC unset (the scene writes its default). A plane that
      // cannot scan out the fourcc/modifier force-composites in the allocator.
      const bool is_yuv = IsYuvFourcc(db.fourcc);
      desc.content_type = is_yuv ? drm::planes::ContentType::Video
                                 : drm::planes::ContentType::Generic;
      desc.display.color_encoding = ToColorEncoding(db.color_space);
      desc.display.color_range = ToColorRange(db.color_range);
      // HDR video also carries its wide-gamut primaries + source EOTF, so the
      // scene auto-derives the connector's Colorspace (BT.2020) and the HDR
      // signaling from the layer — without which the sink never sees BT.2020
      // colorimetry and stays in SDR. The frame's mastering metadata
      // (luminance / MaxCLL) rides set_output_metadata above.
      ICompositorSurface::Dmabuf::HdrMetadata hmeta{};
      const bool pv_is_hdr = pv_drives_hdr && fl.pv_surface &&
                             fl.pv_surface->GetHdrMetadata(&hmeta);
      if (pv_is_hdr) {
        desc.display.color_primaries = drm::scene::ColorPrimaries::Bt2020;
        desc.display.source_eotf =
            hmeta.transfer == 2 ? drm::display::TransferFunction::Bt2100Hlg
                                : drm::display::TransferFunction::SmpteSt2084Pq;
      }
      desc.identity_tag = fl.pv_tag;
      auto handle = scene_->add_layer(std::move(desc));
      if (!handle) {
        ihs::log::warn("[DrmCompositor] LayerScene::add_layer (pv): {}",
                       handle.error().message());
        // Delivered but never reached a pool that would release it (see above).
        if (fl.pv_surface) {
          fl.pv_surface->OnScanoutRelease(db.buffer_id);
        }
        return PresentViaGlFallback(layers, layer_count);
      }
      // Set on the layer rather than in desc: a layer marks its alpha as set
      // only through set_alpha, and one that is not marked is never written
      // back to opaque.
      if (fl.pv_alpha != 0xFFFF) {
        if (auto* added = scene_->find_by_identity_tag(fl.pv_tag);
            added != nullptr) {
          added->set_alpha(fl.pv_alpha);
        }
      }
      scene_pv_tags_.push_back(fl.pv_tag);
      // Now committed into the scene, this PV drives the connector's
      // HDR_OUTPUT_METADATA (topmost surviving HDR PV wins).
      if (pv_is_hdr) {
        output_hdr = ToHdrSourceMetadata(hmeta);
      }
      if (fl.pv_surface) {
        fl.pv_surface->AckDmabufScanout(db.buffer_id);
      }
      if (backend_->cfg_.debug_backend) {
        ihs::log::debug(
            "[DrmCompositor] platform-view scene layer added: layer {} {}x{} "
            "fmt=0x{:08x} mod=0x{:016x} dst=({},{} {}x{}) rot=0x{:x}",
            fl.pv_index, db.width, db.height, fl.pv_fourcc, db.modifier,
            pv_dst.x, pv_dst.y, pv_dst.w, pv_dst.h, place.rotation);
      }
    }
  }
  if (backend_->cfg_.debug_backend &&
      (bs_new || pv_new || bs_pruned || pv_pruned)) {
    ihs::log::debug(
        "[pv-churn] bs: reused={} new={} pruned={} | pv: reused={} new={} "
        "pruned={}",
        bs_reused, bs_new, bs_pruned, pv_reused, pv_new, pv_pruned);
  }

  // GL has changed the planes since the scene's last commit: send all it knows
  // of them, from the test on, or that is of a state they are not in.
  if (scene_stale_) {
    scene_->set_force_full_property_writes(true);
  }

  // TEST_ONLY probe: if any layer would land in the composition
  // bucket, route the frame through PresentViaGlFallback. The GL
  // composite path is materially faster than drm-cxx's CompositeCanvas
  // over uncached GBM read-back for backing-store layers, and PVs
  // already short-circuited above.
  //
  // Not for a frame just like the one before, but for its buffer: the kernel
  // took that one, and checks this one as it is committed.  The test costs as
  // much as the commit itself.
  const bool known =
      lone && bs_new == 0 && bs_pruned == 0 && pv_pruned == 0 &&
      plane_mode_set_ && scene_owns_crtc_ && !scene_rebound_ && !scene_stale_ &&
      !scene_test_rejected_ &&
      was_plain.Matches(PlainFrameOf(*layers[0], *frame_layers[0].store));
  drm::expected<drm::scene::CommitReport, std::error_code> test =
      drm::scene::CommitReport{};
  if (!known) {
    const EglCurrentGuard keep_context;
    test = scene_->test();
    scene_tests_.fetch_add(1, std::memory_order_acq_rel);
  }
  if (!test) {
    if (test.error() == std::errc::permission_denied) {
      if (!paused_.load(std::memory_order_acquire)) {
        ihs::log::warn(
            "[DrmCompositor] LayerScene::test: master revoked (EACCES); "
            "skip frame");
      }
      return false;
    }
    // Latch, so a rejection that persists costs one line rather than one a
    // frame -- 574 in a ten second run on hardware that rejects the scene's
    // plane choice, which buries everything else in the log. Paired with the
    // resume line below, the pair also shows how the rejection behaves: on
    // that hardware the two alternate, which is what revealed the scene was
    // retrying a different plane each frame rather than settling.
    if (!scene_test_rejected_) {
      scene_test_rejected_ = true;
      ihs::log::warn(
          "[DrmCompositor] LayerScene::test: {}; routing through GL "
          "(logged once until it succeeds again)",
          test.error().message());
    }
    scene_backoff_.Rejected(frame_shape);
    return PresentViaGlFallback(layers, layer_count);
  }
  if (scene_test_rejected_) {
    scene_test_rejected_ = false;
    ihs::log::info(
        "[DrmCompositor] LayerScene::test accepted again; scene path resumed");
  }
  for (const auto& p : test->placements) {
    if (p.placement == drm::scene::LayerPlacement::Composited ||
        p.placement == drm::scene::LayerPlacement::Unassigned) {
      if (backend_->cfg_.debug_backend) {
        ihs::log::debug(
            "[DrmCompositor] LayerScene test: layer {} {}; routing through "
            "GL fallback",
            p.handle.id,
            p.placement == drm::scene::LayerPlacement::Composited
                ? "composited"
                : "unassigned");
      }
      scene_backoff_.Rejected(frame_shape);
      return PresentViaGlFallback(layers, layer_count);
    }
  }

  if (backend_->cfg_.debug_backend) {
    backend_->flip_submit_ns_ = LibFlutterEngine->GetCurrentTime();
  }

  // LayerScene injects ALLOW_MODESET implicitly on its first commit,
  // so the embedder doesn't manage plane_mode_set_ for this path.
  const bool was_first_commit_pre = !plane_mode_set_;

  // A mid-session change in the plane set -- a platform-view overlay plane
  // appearing (pv_new) or leaving (pv_pruned) -- must go through the same
  // blocking ALLOW_MODESET commit as the very first commit. The steady-state
  // NONBLOCK path returns EBUSY when it brings a plane up/down (observed on V3D
  // as the GL->scene transition adds the video plane), and latching GL fallback
  // on that transient error kills the plane path for the whole session. Only
  // the PV plane's presence matters here; backing-store FB swaps on an
  // already-live plane stay on the fast NONBLOCK path.
  const bool plane_topology_changed = (pv_new != 0 || pv_pruned != 0);
  const bool blocking_modeset =
      was_first_commit_pre || plane_topology_changed || scene_rebound_;

  std::vector<GbmBackingStore*> slot_stores;
  slot_stores.reserve(frame_layers.size());
  for (const auto& fl : frame_layers) {
    slot_stores.push_back(fl.store);
  }

  // Every backing store is on a plane, so the display has to wait for the GPU
  // to finish drawing it.  With a fence the kernel does that behind the
  // commit, and this thread goes on to the next frame meanwhile; without one
  // it waits here.  A blocking commit would wait for the fence anyway.  Set
  // after test(), which acquires the buffers as well and would take the fence.
  scene_frame_fenced_ = !blocking_modeset && out_.resolved().scene_fence &&
                        FenceSceneFrame(slot_stores);
  if (!scene_frame_fenced_) {
    glFinish();
  }

  // Two-phase flags, mirroring the legacy direct-scanout path: a modeset commit
  // is a blocking ALLOW_MODESET with NO PAGE_FLIP_EVENT. The kernel doesn't
  // deliver a flip event across a modeset on most drivers (the commit returning
  // is our signal), and combining the ALLOW_MODESET that LayerScene ORs in for
  // first_commit_ with NONBLOCK makes the atomic path return EBUSY against the
  // modeset's still-pending flip — wedging the CRTC. Steady state: NONBLOCK +
  // PAGE_FLIP_EVENT for vsync-locked flips.
  const uint32_t commit_flags =
      blocking_modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET
                       : (DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK);
  const uint64_t t2 = profile ? NsNow() : 0;

  // Every platform-view layer with a new frame goes to the screen on its own
  // plane, straight from the producer's buffer.
  for (const auto& fl : frame_layers) {
    if (fl.pv_tag != nullptr && fl.pv_surface && fl.pv_db.plane_count > 0) {
      presentation_.Note(fl.pv_surface->GetPresentationSink(), fl.pv_db.frame,
                         /*zero_copy=*/true);
    }
  }

  // Signal this frame's HDR metadata on the connector (or clear to SDR when no
  // HDR PV). The scene wires it into the commit below; a no-op on connectors
  // without HDR_OUTPUT_METADATA, and content-hashed so an unchanged value is
  // cheap on repeat.
  scene_->set_output_metadata(output_hdr);

  // Arm before the ioctl. This is the path #649 was reported on: the scene's
  // NONBLOCK commit can complete on the flip reader before this thread gets
  // back, and a latch raised afterwards parks the next baton forever.
  // Same for the slot generation: published before the ioctl, because an event
  // dispatched before this thread returns would otherwise pop a generation that
  // is not in the deque yet, leaving every later slot freed a vblank late.
  ScopedSlotPublish slots(*this, ActiveSlotsOf(slot_stores), !blocking_modeset);

  ScopedFlipArm arm(flip_pending_, backend_->vsync_, !blocking_modeset,
                    drives_vsync_, /*mirror_source_pending=*/false);
  ArmCommitTarget();
  flip_fenced_.store(scene_frame_fenced_, std::memory_order_release);
  committed_ = scene_frame_fenced_ ? presenting_ : DrawTime{};
  scene_frame_fenced_ = false;
  // Staged before the ioctl for the same reason as the latch: an early
  // event reads atomic_serial_ to name what it showed.
  ScopedPresentation pres(*this, blocking_modeset);
  auto report = [this, commit_flags]()
      -> drm::expected<drm::scene::CommitReport, std::error_code> {
#if defined(UNIT_TEST)
    if (refuse_scene_commit_for_test_.exchange(false)) {
      return drm::unexpected<std::error_code>(
          std::make_error_code(std::errc::invalid_argument));
    }
#endif
    const EglCurrentGuard keep_context;
    return scene_->commit(commit_flags, static_cast<IFlipSink*>(this));
  }();
  if (!report) {
    if (report.error() == std::errc::permission_denied) {
      if (!paused_.load(std::memory_order_acquire)) {
        ihs::log::warn(
            "[DrmCompositor] LayerScene::commit: master revoked (EACCES); "
            "skip frame");
      }
      return false;
    }
    // EBUSY: a commit collided with a still-pending flip. The modeset path
    // above handles the known plane-topology case; this is the safety net for
    // any residual transient EBUSY. It clears once the pending flip retires, so
    // skip this frame and retry next present rather than permanently latching
    // GL fallback (which would kill the plane path for the whole session on a
    // single transient error). Drive the next frame ourselves -- no commit
    // landed, so no PAGE_FLIP_EVENT will arrive to return the vsync baton.
    // Latch if it persists.
    if (report.error() == std::errc::device_or_resource_busy) {
      if (++scene_ebusy_streak_ <= kSceneEbusyRetryLimit) {
        arm.Abort();  // clears the latch, then hands the baton back
        pres.Abort();
        return false;  // retry next present
      }
      ihs::log::warn(
          "[DrmCompositor] LayerScene::commit EBUSY x{}; latching GL fallback",
          scene_ebusy_streak_);
    } else if (known) {
      // It was not tested, so this says no more than a failed test would: only
      // this frame goes through GL, and the next is tested.
      ihs::log::warn(
          "[DrmCompositor] LayerScene::commit: {}; routing this frame through "
          "GL",
          report.error().message());
      arm.Abort();
      pres.Abort();
      slots.Abort();
      return PresentViaGlFallback(layers, layer_count);
    }
    ihs::log::warn(
        "[DrmCompositor] LayerScene::commit failed ({}); latching GL "
        "fallback for remaining session",
        report.error().message());
    fallback_latched_ = true;
    arm.Abort();
    pres.Abort();
    slots.Abort();
    return PresentViaGlFallback(layers, layer_count);
  }
  slots.Commit();
#if defined(UNIT_TEST)
  // See the note on the other path: a test blocks here, with the commit in
  // flight, to force the completion ahead of the publish.
  if (on_commit_returned_) {
    on_commit_returned_();
  }
#endif
  scene_ebusy_streak_ = 0;  // a clean commit clears the transient-EBUSY streak
  scene_backoff_.Accepted();
  scene_owns_crtc_ = true;
  atomic_owns_crtc_ = false;
  scene_rebound_ = false;
  // Back on the plane path, the scene returns what it holds as it commits.
  scene_hold_pending_ = false;
  if (pv_new != 0 || pv_reused != 0 || pv_pruned != 0) {
    scene_holds_pv_ = true;
  }
  if (scene_stale_) {
    scene_->set_force_full_property_writes(false);
    scene_stale_ = false;
  }
  pres.Commit();
  scene_commit_seq_ = report->commit_seq;
  if (lone && report->layers_assigned == 1) {
    plain_ = PlainFrameOf(*layers[0], *frame_layers[0].store);
  }
  // The scene queues what it hands back after its ioctl returns. A flip that
  // completed before then found nothing to send (see OnFlipEvent), and none
  // may follow, so send it now, with what that flip displaced.
  if (!flip_pending_.load(std::memory_order_acquire)) {
    DrainDeferredScanoutReleases();
    (void)ReleaseDisplacedLocked();
  }

  // Report each platform view's scanout plane back through its surface (feeds
  // the DRM_PLANE grant accessor, ihs_pv_grant_drm_plane_id). commit() ran
  // record_placement above, so last_assigned_plane_id() is this frame's. Every
  // layer is on a plane here -- the test() check above routes to GL fallback if
  // any layer would be composited -- so PVs get their non-zero plane id; the
  // fallback path reports 0 for them.
  //
  // A view with several layers has several planes; it reports its lowest
  // placed layer's, which is where a direct-scanout producer's video is.
  std::vector<const ICompositorSurface*> reported;
  for (const auto& fl : frame_layers) {
    if (fl.pv_tag == nullptr || !fl.pv_surface ||
        std::find(reported.begin(), reported.end(), fl.pv_surface.get()) !=
            reported.end()) {
      continue;
    }
    reported.push_back(fl.pv_surface.get());
    uint32_t plane_id = 0;
    if (const auto* layer = scene_->find_by_identity_tag(fl.pv_tag)) {
      plane_id = layer->last_assigned_plane_id().value_or(0);
    }
    fl.pv_surface->SetScanoutPlane(plane_id);
  }

  if (blocking_modeset) {
    // A blocking ALLOW_MODESET commit landed (first commit, or a plane-topology
    // change). It carries no PAGE_FLIP_EVENT, so no flip completion will arrive
    // to return the vsync baton -- kick it ourselves, same as the legacy path
    // and PresentDirectOverlay. The genuine first commit also latches
    // plane_mode_set_ and verifies the pipe.
    if (was_first_commit_pre) {
      plane_mode_set_ = true;
      VerifyPipeRunning();
    }
    flip_pending_.store(false, std::memory_order_release);
    if (drives_vsync_) {
      (void)backend_->vsync_.DeliverParkedBaton();
    }
  } else {
    arm.Commit();
  }

  // Rotate every BS pool that participated. Same slot-pipeline
  // bookkeeping as the legacy path — the scene path does not touch
  // these data structures, so the existing in_flight_slots_ /
  // scanning_slots_ release semantics still apply.
  std::vector<PendingRotation> rotations;
  ChooseNextSlots(slot_stores, rotations);
  const bool any_rotated = ApplyRotations(rotations);
  if (any_rotated) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }
  // A blocking commit gets no PAGE_FLIP_EVENT, so nothing will ever pop its
  // generation off the deque: promote it straight to scanning and free
  // whatever it displaced. The nonblocking case was published before the
  // ioctl, so there is nothing to do for it here. Keyed on the commit being
  // blocking rather than on it being the first: a blocking cursor enable gets
  // no event either, and pushing its generation onto the deque left it there
  // for good.
  if (blocking_modeset && !slots.slots().empty()) {
    std::lock_guard<std::mutex> lock(slot_pipeline_mu_);
    for (auto& ref : scanning_slots_) {
      ref.store->pool[ref.slot_idx].state = GbmBackingStore::Slot::State::Free;
    }
    scanning_slots_ = slots.slots();
    for (auto& ref : scanning_slots_) {
      ref.store->pool[ref.slot_idx].state =
          GbmBackingStore::Slot::State::Pending;
    }
  }

  if (backend_->cfg_.debug_backend) {
    ihs::log::debug(
        "[DrmCompositor] LayerScene commit: total={} assigned={} "
        "composited={} unassigned={} skipped={} props_written={} "
        "fbs_attached={}",
        report->layers_total, report->layers_assigned,
        report->layers_composited, report->layers_unassigned,
        report->layers_skipped_no_frame, report->properties_written,
        report->fbs_attached);
  }

  if (profile && profile_) {
    const uint64_t t3 = NsNow();
    const uint64_t wait_ns = t1 - t0;
    const uint64_t compose_ns = t2 - t1;
    const uint64_t commit_ns = t3 - t2;
    const uint64_t total_ns = t3 - t0;
    profile_->p.account(wait_ns, compose_ns, /*test=*/0, commit_ns, total_ns);
    if (profile_->p.frames >= kProfileWindow) {
      const auto& s = profile_->p;
      const auto ms = [&](uint64_t ns_sum) {
        return static_cast<double>(ns_sum) /
               (static_cast<double>(s.frames) * 1e6);
      };
      const auto ms_max = [](uint64_t ns) {
        return static_cast<double>(ns) / 1e6;
      };
      // Debug, not info: repeats every window for the life of the process.
      ihs::log::debug(
          "[DrmCompositor] scene profile (n={}): wait={:.2f}ms (max {:.2f})  "
          "compose={:.2f}ms (max {:.2f})  commit={:.2f}ms (max {:.2f})  "
          "total={:.2f}ms (max {:.2f})",
          s.frames, ms(s.wait_sum_ns), ms_max(s.wait_max_ns),
          ms(s.compose_sum_ns), ms_max(s.compose_max_ns), ms(s.commit_sum_ns),
          ms_max(s.commit_max_ns), ms(s.total_sum_ns), ms_max(s.total_max_ns));
      profile_->p.reset();
    }
  }
  return true;
}

// ─── Direct-overlay mode (zero-copy scene present) ───────────────────────

bool DrmCompositor::ProbePrimaryReflectY(const uint32_t primary_id,
                                         const bool enum_hint) {
  if (primary_id == 0 || !modeset_) {
    return enum_hint;
  }

  // Cache the primary + other non-cursor planes' property IDs locally;
  // the probe disables the others so residual fbcon state can't taint
  // the TEST result.
  const int fd = card_fd();
  drm::PropertyStore pp;
  if (auto r = pp.cache_properties(fd, primary_id, DRM_MODE_OBJECT_PLANE); !r) {
    ihs::log::warn("[DrmCompositor] REFLECT_Y probe: cache primary props: {}",
                   r.error().message());
    return enum_hint;
  }
  for (const auto* p : plane_registry_->for_crtc(out_.crtc_index())) {
    if (p->type == drm::planes::DRMPlaneType::CURSOR || p->id == primary_id) {
      continue;
    }
    (void)pp.cache_properties(fd, p->id, DRM_MODE_OBJECT_PLANE);
  }

  // The probe needs a real FB on the primary, and it must be the SAME
  // format the direct path actually scans out: the backing-store format
  // (bs_format, an alpha format), NOT primary_format (opaque). vc4's
  // primary accepts XRGB+REFLECT_Y but rejects ARGB+REFLECT_Y, so a BG
  // (XRGB) probe false-positives. Use a throwaway bs_format FB —
  // TEST_ONLY validates config only (format/modifier/rotation/rects), so
  // its pixels need no clear.
  const uint32_t probe_format = out_.resolved().bs_format;
  GbmBackingStore probe_fb{};
  if (!CreateGbmStore(probe_fb, out_.mode_width(), out_.mode_height(),
                      probe_format, /*pool_size=*/1,
                      /*force_scanout=*/true) ||
      !EnsureDrmFbId(probe_fb)) {
    ihs::log::warn("[DrmCompositor] REFLECT_Y probe: test FB create failed");
    DestroyGbmStore(probe_fb);
    return enum_hint;
  }

  const uint32_t crtc_id = out_.crtc_id();
  const uint32_t mode_w = out_.mode_width();
  const uint32_t mode_h = out_.mode_height();

  // TEST_ONLY commit: power up the pipe (modeset), bind the probe FB to
  // the primary at the requested rotation, disable every other non-cursor
  // plane. Returns true iff the kernel validates the transaction. The
  // primary's zpos is deliberately NOT written — it's a fixed slot on
  // these drivers and writing it would EINVAL, masking the REFLECT_Y
  // result we're actually probing for.
  auto try_rotation = [&](const uint64_t rotation) -> bool {
    drm::AtomicRequest req(card_device());
    if (!req.valid()) {
      return false;
    }
    if (auto r = modeset_->attach(req); !r) {
      return false;
    }
    auto set = [&](const uint32_t obj, const char* name,
                   const uint64_t value) -> bool {
      auto pid = pp.property_id(obj, name);
      return pid && req.add_property(obj, *pid, value).has_value();
    };
    if (!set(primary_id, "FB_ID", probe_fb.active().drm_fb_id) ||
        !set(primary_id, "CRTC_ID", crtc_id) || !set(primary_id, "CRTC_X", 0) ||
        !set(primary_id, "CRTC_Y", 0) || !set(primary_id, "CRTC_W", mode_w) ||
        !set(primary_id, "CRTC_H", mode_h) || !set(primary_id, "SRC_X", 0) ||
        !set(primary_id, "SRC_Y", 0) ||
        !set(primary_id, "SRC_W", static_cast<uint64_t>(mode_w) << 16) ||
        !set(primary_id, "SRC_H", static_cast<uint64_t>(mode_h) << 16) ||
        !set(primary_id, "rotation", rotation)) {
      return false;
    }
    for (const auto* p : plane_registry_->for_crtc(out_.crtc_index())) {
      if (p->type == drm::planes::DRMPlaneType::CURSOR || p->id == primary_id) {
        continue;
      }
      if (auto fb_pid = pp.property_id(p->id, "FB_ID")) {
        (void)req.add_property(p->id, *fb_pid, 0);
      }
      if (auto crtc_pid = pp.property_id(p->id, "CRTC_ID")) {
        (void)req.add_property(p->id, *crtc_pid, 0);
      }
    }
    constexpr uint32_t test_flags =
        DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET;
    return req.test(test_flags).has_value();
  };

  // Isolate REFLECT_Y: if the primary takes the BS format with REFLECT_Y
  // it's genuinely capable; if it rejects REFLECT_Y but accepts ROTATE_0
  // with the same FB, REFLECT_Y is the specific culprit → route to an
  // overlay. If both fail (primary can't scan this format at all) the
  // probe can't isolate REFLECT_Y, so defer to the enum hint.
  bool result = enum_hint;
  const char* verdict = "inconclusive (both ROTATE_0 and REFLECT_Y failed)";
  if (try_rotation(DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_Y)) {
    result = true;
    verdict = "accepts REFLECT_Y (direct scanout on primary OK)";
  } else if (try_rotation(DRM_MODE_ROTATE_0)) {
    result = false;
    verdict = "rejects REFLECT_Y, accepts ROTATE_0 -> route BS to overlay";
  }
  DestroyGbmStore(probe_fb);

  ihs::log::info("[DrmCompositor] REFLECT_Y probe: primary {} {} (verdict={})",
                 primary_id, verdict, result);
  return result;
}

bool DrmCompositor::InitDirectOverlay() {
  // Pick the PRIMARY (the opaque-BG target) and the first OVERLAY that
  // advertises both the backing-store scanout format and REFLECT_Y. The
  // overlay carries the bottom-up GL-rendered BS and flips it to scanout
  // order; the primary scans out a mode-sized opaque BG so amdgpu DC's
  // "primary must cover the CRTC" check is satisfied. Mirrors
  // InitFramedMode's plane selection, but the overlay format is the BS
  // (alpha) format and the overlay must also support REFLECT_Y.
  const uint32_t bg_format = out_.resolved().primary_format;
  const uint32_t bs_format = out_.resolved().bs_format;
  const uint64_t want_overlay_zpos = primary_zpos_ + 1;
  const int fd = card_fd();

  for (const auto* p : plane_registry_->for_crtc(out_.crtc_index())) {
    if (p->type == drm::planes::DRMPlaneType::PRIMARY &&
        framed_primary_id_ == 0) {
      framed_primary_id_ = p->id;
      continue;
    }
    if (p->type == drm::planes::DRMPlaneType::OVERLAY &&
        direct_overlay_id_ == 0) {
      if (!p->supports_format(bs_format) || !PlaneSupportsReflectY(*p)) {
        continue;
      }
      // Clamp the requested zpos to the advertised range; when immutable
      // we take whatever the overlay reports (the commit still succeeds
      // as long as primary and overlay don't collide on one zpos).
      uint64_t zpos = want_overlay_zpos;
      if (p->zpos_min.has_value() && zpos < *p->zpos_min) {
        zpos = *p->zpos_min;
      }
      if (p->zpos_max.has_value() && zpos > *p->zpos_max) {
        zpos = *p->zpos_max;
      }
      direct_overlay_id_ = p->id;
      direct_overlay_zpos_ = zpos;
    }
  }
  if (framed_primary_id_ == 0 || direct_overlay_id_ == 0) {
    ihs::log::info(
        "[DrmCompositor] direct-overlay needs 1 primary + 1 REFLECT_Y overlay "
        "supporting the BS format on CRTC {} (primary={}, overlay={}); using "
        "scene path",
        out_.crtc_id(), framed_primary_id_, direct_overlay_id_);
    return false;
  }

  // Cache property IDs for primary + overlay so PresentDirectOverlay
  // builds the atomic request without per-frame kernel round-trips.
  if (auto r = framed_props_.cache_properties(fd, framed_primary_id_,
                                              DRM_MODE_OBJECT_PLANE);
      !r) {
    ihs::log::error("[DrmCompositor] direct-overlay cache primary props: {}",
                    r.error().message());
    return false;
  }
  if (auto r = framed_props_.cache_properties(fd, direct_overlay_id_,
                                              DRM_MODE_OBJECT_PLANE);
      !r) {
    ihs::log::error("[DrmCompositor] direct-overlay cache overlay props: {}",
                    r.error().message());
    return false;
  }
  // Cache the other non-cursor planes we disable each frame so their
  // FB_ID/CRTC_ID IDs resolve from cache.
  for (const auto* p : plane_registry_->for_crtc(out_.crtc_index())) {
    if (p->type == drm::planes::DRMPlaneType::CURSOR) {
      continue;
    }
    if (p->id == framed_primary_id_ || p->id == direct_overlay_id_) {
      continue;
    }
    (void)framed_props_.cache_properties(fd, p->id, DRM_MODE_OBJECT_PLANE);
  }

  // Mode-sized opaque BG pinned to the primary for the session. Filled
  // with black once; the overlay carries all moving pixels. The GL
  // context is current here (InitPlaneAllocator runs inside
  // EnsureGlCapsProbed), so the clear is safe. ProbePrimaryReflectY
  // creates this same store as its TEST FB, so reuse it when valid.
  if (!EnsureBgStore(bg_format, "direct-overlay")) {
    return false;
  }

  ihs::log::info(
      "[DrmCompositor] direct-overlay mode: primary(BG)={} overlay(BS)={} "
      "(zpos={}), CRTC {}x{}",
      framed_primary_id_, direct_overlay_id_, direct_overlay_zpos_,
      out_.mode_width(), out_.mode_height());
  return true;
}

bool DrmCompositor::EnsureBgStore(const uint32_t format, const char* what) {
  if (bg_store_valid_) {
    return true;
  }
  if (!CreateGbmStore(bg_store_, out_.mode_width(), out_.mode_height(), format,
                      /*pool_size=*/1,
                      /*force_scanout=*/true) ||
      !EnsureDrmFbId(bg_store_)) {
    ihs::log::error("[DrmCompositor] {} BG GBM store create failed", what);
    return false;
  }
  glBindFramebuffer(GL_FRAMEBUFFER, bg_store_.fbo);
  glDisable(GL_SCISSOR_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glFinish();  // commit BG pixels before the first atomic scanout binds it
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  bg_store_valid_ = true;
  return true;
}

void DrmCompositor::RotateShownStore(GbmBackingStore& store,
                                     const std::vector<SlotRef>& shown,
                                     const bool blocking) {
  if (store.pool_size <= 1) {
    return;
  }
  std::vector<PendingRotation> rotations;
  ChooseNextSlots({&store}, rotations);
  if (ApplyRotations(rotations)) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }
  // A blocking commit gets no event, so its generation has to be promoted here
  // rather than left on the deque for good.
  if (blocking && !shown.empty()) {
    const std::lock_guard<std::mutex> lock(slot_pipeline_mu_);
    for (auto& ref : scanning_slots_) {
      ref.store->pool[ref.slot_idx].state = GbmBackingStore::Slot::State::Free;
    }
    scanning_slots_ = shown;
    for (auto& ref : scanning_slots_) {
      ref.store->pool[ref.slot_idx].state =
          GbmBackingStore::Slot::State::Pending;
    }
  }
}

bool DrmCompositor::PresentDirectOverlay(const FlutterLayer** layers,
                                         const size_t count) {
  const bool profile = ProfileEnabled();
  const uint64_t t0 = profile ? NsNow() : 0;

  if (!WaitForPendingFlip()) {
    return PresentViaGlFallback(layers, count);
  }
  WaitForRepaintWindow(LatchesPlatformViews(layers, count));
  const uint64_t t1 = profile ? NsNow() : 0;

  // Find the single backing-store layer. Any platform-view layer, or
  // anything other than exactly one BS layer, forces the GL fallback —
  // multi-layer / PV direct-overlay is a follow-on.
  GbmBackingStore* store = nullptr;
  size_t bs_layers = 0;
  for (size_t i = 0; i < count; ++i) {
    const FlutterLayer* fl = layers[i];
    if (!fl) {
      continue;
    }
    if (fl->type == kFlutterLayerContentTypePlatformView) {
      return PresentViaGlFallback(layers, count);
    }
    if (fl->type == kFlutterLayerContentTypeBackingStore && fl->backing_store) {
      ++bs_layers;
      if (auto* baton =
              static_cast<StoreBaton*>(fl->backing_store->user_data)) {
        store = baton->store;
      }
    }
  }
  if (bs_layers != 1 || !store) {
    return PresentViaGlFallback(layers, count);
  }

  // KMS framebuffer on the BS BO's active slot. Bail to GL on failure.
  if (!EnsureDrmFbId(*store) || store->active().drm_fb_id == 0) {
    return PresentViaGlFallback(layers, count);
  }

  // Sync Flutter's GPU writes to the BS BO before the kernel scans it.
  // The scene path uses the same synchronous drain (IN_FENCE_FD on the
  // overlay is a follow-on).
  glFinish();

  // ── Build the atomic request ──
  drm::AtomicRequest req(card_device());
  if (!req.valid()) {
    ihs::log::warn(
        "[DrmCompositor] direct-overlay: AtomicRequest alloc failed");
    return PresentViaGlFallback(layers, count);
  }

  const uint32_t crtc_id = out_.crtc_id();
  const uint32_t mode_w = out_.mode_width();
  const uint32_t mode_h = out_.mode_height();
  const bool dump = backend_->cfg_.debug_backend && !plane_mode_set_;

  // First commit only: power up the pipe (MODE_ID / ACTIVE / CRTC_ID).
  if (!plane_mode_set_ && modeset_) {
    if (auto r = modeset_->attach(req); !r) {
      ihs::log::warn("[DrmCompositor] direct-overlay: modeset attach: {}",
                     r.error().message());
      return PresentViaGlFallback(layers, count);
    }
  }

  auto set = [&](const uint32_t obj, const char* name,
                 const uint64_t value) -> bool {
    auto pid = framed_props_.property_id(obj, name);
    if (!pid) {
      ihs::log::warn(
          "[DrmCompositor] direct-overlay: property {}.{} missing: {}", obj,
          name, pid.error().message());
      return false;
    }
    if (auto r = req.add_property(obj, *pid, value); !r) {
      ihs::log::warn("[DrmCompositor] direct-overlay: add_property {}.{}: {}",
                     obj, name, r.error().message());
      return false;
    }
    if (dump) {
      ihs::log::debug(
          "[DrmCompositor] direct-overlay prop: obj={} pid={} {}={}", obj, *pid,
          name, value);
    }
    return true;
  };

  // Primary: persistent mode-sized opaque BG covering the whole CRTC.
  if (!set(framed_primary_id_, "FB_ID", bg_store_.active().drm_fb_id) ||
      !set(framed_primary_id_, "CRTC_ID", crtc_id) ||
      !set(framed_primary_id_, "CRTC_X", 0) ||
      !set(framed_primary_id_, "CRTC_Y", 0) ||
      !set(framed_primary_id_, "CRTC_W", mode_w) ||
      !set(framed_primary_id_, "CRTC_H", mode_h) ||
      !set(framed_primary_id_, "SRC_X", 0) ||
      !set(framed_primary_id_, "SRC_Y", 0) ||
      !set(framed_primary_id_, "SRC_W", static_cast<uint64_t>(mode_w) << 16) ||
      !set(framed_primary_id_, "SRC_H", static_cast<uint64_t>(mode_h) << 16)) {
    return PresentViaGlFallback(layers, count);
  }
  if (auto pid = framed_props_.property_id(framed_primary_id_, "zpos")) {
    if (const auto immut =
            framed_props_.is_immutable(framed_primary_id_, "zpos");
        !immut || !*immut) {
      (void)req.add_property(framed_primary_id_, *pid, primary_zpos_);
    }
  }

  // Overlay: the Flutter backing store, direct-scanned over the full
  // CRTC with REFLECT_Y (the overlay supports it — that's the point).
  const uint64_t src_w = static_cast<uint64_t>(store->width) << 16;
  const uint64_t src_h = static_cast<uint64_t>(store->height) << 16;
  if (!set(direct_overlay_id_, "FB_ID", store->active().drm_fb_id) ||
      !set(direct_overlay_id_, "CRTC_ID", crtc_id) ||
      !set(direct_overlay_id_, "CRTC_X", 0) ||
      !set(direct_overlay_id_, "CRTC_Y", 0) ||
      !set(direct_overlay_id_, "CRTC_W", mode_w) ||
      !set(direct_overlay_id_, "CRTC_H", mode_h) ||
      !set(direct_overlay_id_, "SRC_X", 0) ||
      !set(direct_overlay_id_, "SRC_Y", 0) ||
      !set(direct_overlay_id_, "SRC_W", src_w) ||
      !set(direct_overlay_id_, "SRC_H", src_h) ||
      !set(direct_overlay_id_, "rotation",
           DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_Y)) {
    return PresentViaGlFallback(layers, count);
  }
  if (auto pid = framed_props_.property_id(direct_overlay_id_, "zpos")) {
    if (const auto immut =
            framed_props_.is_immutable(direct_overlay_id_, "zpos");
        !immut || !*immut) {
      (void)req.add_property(direct_overlay_id_, *pid, direct_overlay_zpos_);
    }
  }

  // Disable every other non-cursor plane so the commit doesn't inherit
  // stale FB/CRTC/zpos from fbcon or a prior session.
  for (const auto* p : plane_registry_->for_crtc(out_.crtc_index())) {
    if (p->type == drm::planes::DRMPlaneType::CURSOR) {
      continue;
    }
    if (p->id == framed_primary_id_ || p->id == direct_overlay_id_) {
      continue;
    }
    if (auto fb_pid = framed_props_.property_id(p->id, "FB_ID")) {
      (void)req.add_property(p->id, *fb_pid, 0);
    }
    if (auto crtc_pid = framed_props_.property_id(p->id, "CRTC_ID")) {
      (void)req.add_property(p->id, *crtc_pid, 0);
    }
  }

  // ── Commit ──
  if (backend_->cfg_.debug_backend) {
    backend_->flip_submit_ns_ = LibFlutterEngine->GetCurrentTime();
  }

  // Stage the HW cursor into this commit (rides the same flip; see
  // StageCursorInto); its first plane-enable forces a blocking frame.
  const bool was_first_commit_pre = !plane_mode_set_;
  // `blocking` also covers a cursor first-enable; `was_first_commit_pre`
  // stays "initial modeset" for the slot-pipeline bookkeeping below.
  const bool blocking = was_first_commit_pre || StageCursorInto(req);
  const uint32_t commit_flags =
      blocking ? DRM_MODE_ATOMIC_ALLOW_MODESET
               : (DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK);
  const uint64_t t2 = profile ? NsNow() : 0;

  // Arm before the ioctl: a NONBLOCK commit's event can be dispatched before
  // we get back here, and a latch raised afterwards is a latch for a flip
  // that already retired (#649). The arm disarms itself on every exit below
  // that does not reach SettleAtomicCommit.
  // Published before the ioctl, like the latch and for the same reason.
  ScopedSlotPublish slots(*this, ActiveSlotsOf({store}), !blocking);

  ScopedFlipArm arm(flip_pending_, backend_->vsync_, !blocking, drives_vsync_,
                    /*mirror_source_pending=*/false);
  ArmCommitTarget();
  // Staged before the ioctl for the same reason as the latch: an early
  // event reads atomic_serial_ to name what it showed.
  ScopedPresentation pres(*this, blocking);
  if (auto r = req.commit(commit_flags, static_cast<IFlipSink*>(this)); !r) {
    if (r.error() == std::errc::permission_denied) {
      if (!paused_.load(std::memory_order_acquire)) {
        ihs::log::warn(
            "[DrmCompositor] direct-overlay commit: master revoked (EACCES); "
            "skip frame");
      }
      return false;
    }
    ihs::log::warn(
        "[DrmCompositor] direct-overlay atomic commit failed ({}); latching GL "
        "fallback for remaining session",
        r.error().message());
    fallback_latched_ = true;
    // Before the fallback, not at scope exit: PresentViaGlFallback waits out
    // the latch, so leaving it armed would burn the full timeout.
    arm.Abort();
    pres.Abort();
    slots.Abort();
    return PresentViaGlFallback(layers, count);
  }

  SettleAtomicCommit(arm, blocking);
  pres.Commit();
  slots.Commit();
  atomic_owns_crtc_ = true;

  // Rotate the BS pool slot so Flutter's next render targets a different
  // BO than the one the kernel is scanning out. Same slot-release
  // pipeline bookkeeping as the scene path.
  RotateShownStore(*store, slots.slots(), blocking);

  if (profile && profile_) {
    const uint64_t t3 = NsNow();
    profile_->p.account(t1 - t0, t2 - t1, /*test=*/0, t3 - t2, t3 - t0);
    if (profile_->p.frames >= kProfileWindow) {
      const auto& s = profile_->p;
      const auto ms = [&](uint64_t ns_sum) {
        return static_cast<double>(ns_sum) /
               (static_cast<double>(s.frames) * 1e6);
      };
      const auto ms_max = [](uint64_t ns) {
        return static_cast<double>(ns) / 1e6;
      };
      // Debug, not info: repeats every window for the life of the process.
      ihs::log::debug(
          "[DrmCompositor] direct-overlay profile (n={}): wait={:.2f}ms (max "
          "{:.2f})  sync={:.2f}ms (max {:.2f})  commit={:.2f}ms (max {:.2f})  "
          "total={:.2f}ms (max {:.2f})",
          s.frames, ms(s.wait_sum_ns), ms_max(s.wait_max_ns),
          ms(s.compose_sum_ns), ms_max(s.compose_max_ns), ms(s.commit_sum_ns),
          ms_max(s.commit_max_ns), ms(s.total_sum_ns), ms_max(s.total_max_ns));
      profile_->p.reset();
    }
  }
  return true;
}

// ─── Backing store create / collect ──────────────────────────────────────

bool DrmCompositor::CreateBackingStore(const FlutterBackingStoreConfig* config,
                                       FlutterBackingStore* out) {
  if (drives_vsync_ && draw_start_ns_ == 0) {
    draw_start_ns_ = NsNow();
    // Flutter is done with the frame before, so it has room for another.  Its
    // request came while it had none, and would wait for the next vblank with
    // this thread soon out of work.
    if (queue_on_ && last_draw_slow_ && backend_->AnswerHeldVsync()) {
      early_starts_.fetch_add(1, std::memory_order_acq_rel);
    }
  }
  EnsureGlCapsProbed();

  const auto w = static_cast<uint32_t>(config->size.width);
  const auto h = static_cast<uint32_t>(config->size.height);

  // Flutter backing stores must carry an alpha channel: Skia draws
  // transparent pixels over platform-view cutouts, and the top overlay
  // BS is composited with GL_ONE/GL_ONE_MINUS_SRC_ALPHA. An alpha-less
  // (X-bits) backing store would sample those unused bits as 0xFF and
  // paint opaque black over the PVs. driver_probe picks the alpha
  // sibling of primary_format when the primary plane advertises it in
  // IN_FORMATS, and falls back to primary_format otherwise so
  // direct-scanout still works on drivers whose primary is alpha-less.
  const uint32_t backing_format = out_.resolved().bs_format;

  std::unique_ptr<GbmBackingStore> store;
  bool fresh = false;
  for (auto it = store_pool_.begin(); it != store_pool_.end(); ++it) {
    if (*it && (*it)->width == w && (*it)->height == h &&
        (*it)->format == backing_format) {
      store = std::move(*it);
      store_pool_.erase(it);
      ++store_pool_hits_;
      break;
    }
  }
  if (!store) {
    store = std::make_unique<GbmBackingStore>();
    // Only multi-buffer when direct-scanout is actually reachable.
    // GL composite reads the BS BO as a texture (read-only during the
    // composite step) and writes into comp.fbo, which is already
    // multi-buffered at the comp_idx_ level — so the BS recycle race
    // doesn't exist on that path and the extra BOs are pure memory
    // tax. On Tegra with the nvidia-drm gate active this would 3×
    // the GBM footprint of image-heavy bundles (image_list,
    // wonderous, …) and visibly regress steady-state cadence via
    // GL-driver memory pressure.
    // The queue adds a fourth once a frame needs it (GrowForQueue).
    const size_t pool_size =
        !any_plane_supports_reflect_y_ || (framed_ && !framed_direct_)
            ? 1
            : kFlutterBsPoolSize;
    if (!CreateGbmStore(*store, w, h, backing_format, pool_size)) {
      return false;
    }
    fresh = true;
    ++store_pool_misses_;
  }
  // A new store, or a pooled one whose MSAA target was freed while it sat
  // idle (ReleaseIdleMsaaTargets). That one has no depth/stencil left either,
  // so if the target cannot be built again it gets a single-sample one back.
  if (msaa_samples_ > 1 && (fresh || store->msaa_released)) {
    store->msaa_released = false;
    if (!CreateMsaaTarget(*store) && store->depth_stencil_rb == 0) {
      glBindFramebuffer(GL_FRAMEBUFFER, store->fbo);
      AttachDepthStencil(*store);
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
  }

  auto* baton = new StoreBaton{};
  baton->owner = this;
  baton->store = store.get();
  // Pre-build the LayerBufferSource wrapper for the LayerScene path.
  // It stays in the baton until the first PresentLayers moves it into
  // scene_->add_layer(). If the store retires (CollectBackingStore)
  // before any Present, the wrapper is freed with the baton.
  if (scene_) {
    baton->scene_source = std::make_unique<GbmBackingStoreLayerSource>(
        store.get(), [this](GbmBackingStore& s) { return EnsureDrmFbId(s); });
  }

  out->struct_size = sizeof(FlutterBackingStore);
  out->type = kFlutterBackingStoreTypeOpenGL;
  out->user_data = baton;
  out->open_gl.type = kFlutterOpenGLTargetTypeFramebuffer;
  out->open_gl.framebuffer.target =
      gl_caps_.has_rgb8_rgba8 ? GL_RGBA8_OES : GL_RGBA;
  out->open_gl.framebuffer.name =
      store->msaa_fbo != 0 ? store->msaa_fbo : store->fbo;
  out->open_gl.framebuffer.user_data = baton;
  out->open_gl.framebuffer.destruction_callback = [](void*) {};

  stores_[baton] = std::move(store);

  ++store_create_total_;
  if (stores_.size() > store_peak_live_) {
    store_peak_live_ = stores_.size();
  }
  if (backend_->cfg_.debug_backend) {
    ihs::log::debug(
        "[DrmCompositor] CreateBackingStore {}x{} #{} live={} peak={} "
        "pool(hit={} miss={} idle={})",
        w, h, store_create_total_, stores_.size(), store_peak_live_,
        store_pool_hits_, store_pool_misses_, store_pool_.size());
  }
  return true;
}

DrmCompositor* DrmCompositor::OwnerOf(const FlutterBackingStore* store) {
  if (store == nullptr || store->user_data == nullptr) {
    return nullptr;
  }
  return static_cast<StoreBaton*>(store->user_data)->owner;
}

void DrmCompositor::OnDrawStart() {
  if (drives_vsync_ && draw_start_ns_ != 0) {
    draw_start_ns_ = NsNow();
  }
}

uint64_t DrmCompositor::BufferOf(const FlutterBackingStore& store) {
  return static_cast<const StoreBaton*>(store.user_data)->store->active().id;
}

bool DrmCompositor::CollectBackingStore(const FlutterBackingStore* store) {
  auto* baton = static_cast<StoreBaton*>(store->user_data);
  if (!baton) {
    return false;
  }
  // If the store appeared in a Present this generation, the LayerScene
  // owns a Layer with identity_tag == baton. Drop it before the baton
  // disappears so the scene doesn't leave a stale layer referring to
  // memory we're about to free.
  if (scene_) {
    const std::lock_guard<std::mutex> lock(scene_mu_);
    if (auto* layer = scene_->find_by_identity_tag(baton)) {
      scene_->remove_layer(layer->handle());
    }
  }
  AfterSceneUnlock();
  if (const auto it = stores_.find(baton); it != stores_.end()) {
    // Return the store to the pool instead of destroying it. Keeps the
    // GBM BO + EGLImage + GL FBO/tex/RB and (if already imported) the
    // KMS FB alive for the next matching CreateBackingStore.
    store_pool_.push_back(std::move(it->second));
    stores_.erase(it);
  }
  delete baton;

  ++store_collect_total_;
  if (backend_->cfg_.debug_backend) {
    ihs::log::debug("[DrmCompositor] CollectBackingStore #{} live={} idle={}",
                    store_collect_total_, stores_.size(), store_pool_.size());
  }
  return true;
}

bool DrmCompositor::ReconcileScanoutModifier(const uint32_t fourcc,
                                             uint64_t* const modifier) {
  if (modifier == nullptr) {
    return false;
  }
  // A grant is served before the first present, so the table may not exist
  // yet; build it now rather than answer from an empty one. Scans() reports
  // true when there are no planes to ask, which would silently decline every
  // substitution -- the exact way this change first measured as a no-op.
  if (!EnsurePlaneFormats() || plane_formats_.Scans(fourcc, *modifier)) {
    return false;
  }
  // First entry for this fourcc: formats() is sorted and deduplicated, and any
  // modifier in it is one a plane on this output takes. Leaving the modifier
  // alone when the fourcc is absent entirely is deliberate -- the caller is
  // better placed to fail than we are to invent a format.
  const auto& formats = plane_formats_.formats();
  const auto it = std::find_if(
      formats.begin(), formats.end(),
      [fourcc](const FormatModifierPair& p) { return p.first == fourcc; });
  if (it == formats.end()) {
    return false;
  }
  *modifier = it->second;
  return true;
}

// ─── Session pause / resume ──────────────────────────────────────────────

void DrmCompositor::ReserveCursorPlane(const uint32_t plane_id) {
  {
    const std::lock_guard<std::mutex> lock(scene_mu_);
    cursor_reserved_plane_ = plane_id;
    // Apply immediately in case the scene already exists (cursor wired
    // after the first present); otherwise the scene-build path applies it.
    ApplyCursorReservation();
  }
  AfterSceneUnlock();
}

void DrmCompositor::ApplyCursorReservation() {
  if (!scene_ || cursor_reserved_plane_ == 0) {
    return;
  }
  const uint32_t planes[] = {cursor_reserved_plane_};
  scene_->set_external_reserved_planes(drm::span<const uint32_t>(planes, 1));
  ihs::log::info(
      "[DrmCompositor] reserved cursor plane {} from scene allocator "
      "(disable-unused pass will leave it alone)",
      cursor_reserved_plane_);
}

bool DrmCompositor::OnModeChanged(const drmModeModeInfo& mode,
                                  const uint32_t fb_w,
                                  const uint32_t fb_h,
                                  const uint32_t render_w,
                                  const uint32_t render_h) {
  WaitForQueue();
  const bool extent_changed = fb_w != out_.width() || fb_h != out_.height() ||
                              mode.hdisplay != out_.mode_width() ||
                              mode.vdisplay != out_.mode_height();

  // DrmOutputContext is a value type with no setters, deliberately. Rebuild it
  // rather than opening it up: the CRTC, the connector and the probe result are
  // the same card whichever mode it is driving.
  out_ = DrmOutputContext(
      out_.crtc_id(), out_.crtc_index(), out_.connector_id(), mode, fb_w, fb_h,
      &out_.resolved(), out_.rotation(), render_w, render_h);
  // From the mode timings, not vrefresh: this is the figure frame judging and
  // the repaint window are measured against, so it wants the exact period.
  refresh_ns_ = ModeRefreshPeriodNs(mode.clock, mode.htotal, mode.vtotal);

  bool ok = true;

  // Both of these hold a MODE_ID blob built from the mode they were handed at
  // construction, and the plane path's modeset is attach()ed from the blob --
  // not from out_.mode(). Without the refresh below, a reconfigure would leave
  // the shell pacing to the new timing while the CRTC kept the old one.
  if (modeset_) {
    if (auto r = modeset_->set_mode(mode); !r) {
      ihs::log::error("[DrmCompositor] Modeset::set_mode: {}",
                      r.error().message());
      ok = false;
    }
  }
  if (scene_) {
    {
      const std::lock_guard<std::mutex> lock(scene_mu_);
      auto report = scene_->rebind(out_.crtc_id(), out_.connector_id(), mode);
      if (!report) {
        // Documented as unrecoverable: a partially rebound scene must not be
        // retried. Drop the plane path and let the GL fallback carry frames
        // rather than commit through a scene in an unknown binding.
        ihs::log::error(
            "[DrmCompositor] LayerScene::rebind: {}; disabling the plane path",
            report.error().message());
        planes_available_ = false;
        ok = false;
      } else if (!report->empty()) {
        // Advisory: the rebind completed. Flutter hands us a fresh layer list
        // every present, so a flagged layer is replaced before the next commit
        // anyway -- say so once rather than acting on it.
        ihs::log::warn(
            "[DrmCompositor] LayerScene::rebind flagged {} layer(s) as unfit "
            "for "
            "{}x{}; the next present rebuilds the list",
            report->incompatibilities.size(), mode.hdisplay, mode.vdisplay);
      }
    }
    AfterSceneUnlock();
  }

  // Whatever the next commit is, it has to carry ALLOW_MODESET for the new
  // blob to reach the CRTC.
  plane_mode_set_ = false;

  if (!extent_changed) {
    ihs::log::info(
        "[DrmCompositor] mode changed to {}x{}@{}Hz, refresh period now {} ns",
        mode.hdisplay, mode.vdisplay, mode.vrefresh, refresh_ns_);
    return ok;
  }

  // Everything below is sized to the extent, so it has to go. The commit this
  // compositor has outstanding is the one still sampling those buffers, and
  // the backend's own flip wait does not cover it -- wait it out here and
  // return what it displaced, which is the pair of steps the destructor takes
  // before the same frees.
  (void)WaitForPendingFlip();
  DrainDeferredScanoutReleases();
  ReleaseAllSlots();

  // The lone layer points at one of the stores freed below.  The next present
  // adds it again.
  if (scene_) {
    const std::lock_guard<std::mutex> lock(scene_mu_);
    if (auto* layer = scene_->find_by_identity_tag(&lone_baton_)) {
      scene_->remove_layer(layer->handle());
      scene_layer_batons_.erase(
          std::remove(scene_layer_batons_.begin(), scene_layer_batons_.end(),
                      &lone_baton_),
          scene_layer_batons_.end());
    }
  }

  // Flutter's own backing stores are keyed by (w, h, format) in
  // CreateBackingStore, so the live ones retire on their own and the next
  // frame's allocate fresh. The pool is what would otherwise sit on the old
  // extent's memory for the rest of the session with nothing to match it.
  for (auto& idle : store_pool_) {
    if (idle) {
      DestroyGbmStore(*idle);
    }
  }
  store_pool_.clear();

  // The composition buffers and the BG store are ours and are allocated at a
  // fixed size, so they have to be rebuilt. BG is lazy (EnsureBgStore) on the
  // direct-overlay path and eager on the framed path; clearing the flag covers
  // both.
  for (auto& comp_buf : comp_bufs_) {
    DestroyGbmStore(comp_buf);
  }
  comp_bufs_valid_ = false;
  comp_idx_ = 0;
  if (bg_store_valid_) {
    DestroyGbmStore(bg_store_);
    bg_store_valid_ = false;
  }

  // Framing is the FB-vs-mode comparison, so an extent change can turn it on
  // or off. InitFramedMode only picks planes it has not picked already, so
  // re-running it on an already-framed output is a no-op.
  framed_ = (out_.width() != out_.mode_width()) ||
            (out_.height() != out_.mode_height());
  if (framed_ && !InitFramedMode()) {
    ihs::log::error(
        "[DrmCompositor] extent change: framed-mode init failed; disabling the "
        "plane path");
    planes_available_ = false;
    return false;
  }

  if (planes_available_ && !InitCompositionBuffers()) {
    ihs::log::error(
        "[DrmCompositor] extent change: composition buffer reallocation "
        "failed; disabling the plane path");
    planes_available_ = false;
    return false;
  }

  ihs::log::info(
      "[DrmCompositor] extent changed to mode {}x{}@{}Hz fb {}x{} ({}), "
      "refresh period now {} ns",
      mode.hdisplay, mode.vdisplay, mode.vrefresh, out_.width(), out_.height(),
      framed_ ? "framed" : "full-screen", refresh_ns_);
  return ok;
}

// Hand every backing-store slot the release pipeline is tracking back to Free.
// Used where the flips that would have freed them are never coming: a VT
// switch-out dropped them, or the stores they index are about to be destroyed
// and rebuilt at a new extent. The GbmBackingStore objects outlive their
// contents, so the pointers these refs hold stay good either way.
void DrmCompositor::ReleaseAllSlots() {
  const std::lock_guard<std::mutex> lock(slot_pipeline_mu_);
  for (auto& ref : scanning_slots_) {
    ref.store->pool[ref.slot_idx].state = GbmBackingStore::Slot::State::Free;
  }
  scanning_slots_.clear();
  while (!in_flight_slots_.empty()) {
    for (auto& ref : in_flight_slots_.front()) {
      ref.store->pool[ref.slot_idx].state = GbmBackingStore::Slot::State::Free;
    }
    in_flight_slots_.pop_front();
  }
}

void DrmCompositor::RequestOutputMode(const drmModeModeInfo& mode,
                                      const uint32_t fb_w,
                                      const uint32_t fb_h,
                                      const uint32_t render_w,
                                      const uint32_t render_h) {
  {
    const std::lock_guard<std::mutex> lock(pending_mode_mu_);
    pending_mode_ = PendingOutputMode{mode, fb_w, fb_h, render_w, render_h};
  }
  pending_mode_set_.store(true, std::memory_order_release);
}

void DrmCompositor::ApplyPendingOutputMode() {
  std::optional<PendingOutputMode> next;
  {
    const std::lock_guard<std::mutex> lock(pending_mode_mu_);
    next.swap(pending_mode_);
    pending_mode_set_.store(false, std::memory_order_release);
  }
  if (!next.has_value()) {
    return;
  }
  // OnModeChanged waits out this output's own flip before it frees anything;
  // there is no backend-side surface to quiesce for an additional output.
  if (!OnModeChanged(next->mode, next->fb_w, next->fb_h, next->render_w,
                     next->render_h)) {
    ihs::log::error(
        "[DrmCompositor] crtc={}: mode {}x{}@{}Hz adopted with the plane path "
        "disabled",
        out_.crtc_id(), next->mode.hdisplay, next->mode.vdisplay,
        next->mode.vrefresh);
  }
}

void DrmCompositor::DetachFromCard() {
  SetUnplugged(true);
  flip_pending_.store(false, std::memory_order_release);
  WakeFlipWaiters();
  WaitForQueue();
  DrainDeferredScanoutReleases();
  ReleaseAllSlots();
  {
    const std::lock_guard<std::mutex> lock(scene_mu_);
    if (scene_) {
      for (void* tag : scene_pv_tags_) {
        if (auto* layer = scene_->find_by_identity_tag(tag)) {
          scene_->remove_layer(layer->handle());
        }
      }
    }
    scene_pv_tags_.clear();
    pv_layer_tags_.Clear();
    // Hands back what the producers are waiting for, into the list below.
    scene_.reset();
  }
  DrainDeferredScanoutReleases();
  WaitForVblankCheck();  // it reads the card
  allocator_.reset();
  modeset_.reset();
  plane_registry_.reset();
  planes_available_ = false;

  const auto drop_fbs = [this](GbmBackingStore& store) {
    for (auto& slot : store.pool) {
      if (slot.drm_fb_id != 0) {
        drmModeRmFB(card_fd(), slot.drm_fb_id);
        slot.drm_fb_id = 0;
      }
    }
  };
  for (auto& [baton, store] : stores_) {
    baton->scene_source.reset();
    drop_fbs(*store);
  }
  for (auto& idle : store_pool_) {
    if (idle) {
      drop_fbs(*idle);
    }
  }
  for (auto& comp_buf : comp_bufs_) {
    drop_fbs(comp_buf);
  }
  drop_fbs(bg_store_);
}

void DrmCompositor::SetPaused(const bool paused) {
  paused_.store(paused, std::memory_order_release);
  WakeFlipWaiters();
  // Mirror the pause edge into the scene so its layer sources can
  // drop fd-bound state before the kernel revokes master. Idempotent
  // and infallible per the LayerBufferSource::on_session_paused
  // contract.
  if (paused && scene_) {
    // paused_ is published first: a present waiting on a flip that will not
    // come sees it and lets the scene go.
    const std::lock_guard<std::mutex> lock(scene_mu_);
    scene_->on_session_paused();
  }
  ihs::log::info("[DrmCompositor] session {}", paused ? "paused" : "resumed");
}

void DrmCompositor::OnResume() {
  // The kernel revoked master while we were inactive; whatever flip
  // we had outstanding never fired PAGE_FLIP_EVENT, and on amdgpu the
  // CRTC state can be re-asserted by re-issuing the mode. Clear the
  // latches so the next PresentLayers does a full mode-set, the same
  // way the first commit after Create() does.
  // Dropped, if one was queued: paused_ is still up.
  WaitForQueue();
  flip_pending_.store(false, std::memory_order_release);
  plane_mode_set_ = false;
  paused_.store(false, std::memory_order_release);
  resume_pending_logged_ = false;

  // Rebuild the scene's per-fd kernel state (plane registry, property
  // caches, GEM/FB handles). DrmSession::TakeDevice opts in to
  // preserve_fd_across_resume, so card_device() wraps the same
  // fd that the seat originally handed us — the LayerScene's
  // implementation skips fd-substitution and just re-enumerates.
  if (scene_) {
    const std::lock_guard<std::mutex> lock(scene_mu_);
    auto& dev = const_cast<drm::Device&>(card_device());
    if (auto r = scene_->on_session_resumed(dev); !r) {
      ihs::log::error("[DrmCompositor] LayerScene::on_session_resumed: {}",
                      r.error().message());
    }
  }

  // Drain the BS-slot release pipeline — any flip events that would
  // have freed slots queued before pause never fired. Promote
  // everything to Free so the next render finds usable slots.
  ReleaseAllSlots();

  ihs::log::info("[DrmCompositor] resumed — next commit will re-modeset");
}

// ─── Surface registry ────────────────────────────────────────────────────

void DrmCompositor::RegisterSurface(
    FlutterPlatformViewIdentifier id,
    std::shared_ptr<ICompositorSurface> surface) {
  std::lock_guard lock(surfaces_mu_);
  surfaces_[id] = std::move(surface);
  if (backend_->cfg_.debug_backend) {
    ihs::log::debug("[DrmCompositor] RegisterSurface id={} registry_size={}",
                    id, surfaces_.size());
  }
}

void DrmCompositor::UnregisterSurface(FlutterPlatformViewIdentifier id) {
  std::lock_guard lock(surfaces_mu_);
  surfaces_.erase(id);
  if (backend_->cfg_.debug_backend) {
    ihs::log::debug("[DrmCompositor] UnregisterSurface id={} registry_size={}",
                    id, surfaces_.size());
  }
}

void DrmCompositor::CopySurfacesFrom(const DrmCompositor& other) {
  if (&other == this) {
    return;
  }
  std::scoped_lock lock(surfaces_mu_, other.surfaces_mu_);
  for (const auto& [id, surface] : other.surfaces_) {
    surfaces_.emplace(id, surface);
  }
}

void DrmCompositor::ResizeSurface(FlutterPlatformViewIdentifier id,
                                  int32_t width,
                                  int32_t height) {
  std::shared_ptr<ICompositorSurface> surface_sp;
  {
    std::lock_guard lock(surfaces_mu_);
    if (const auto it = surfaces_.find(id); it != surfaces_.end()) {
      surface_sp = it->second;
    }
  }
  if (surface_sp) {
    surface_sp->OnResize(width, height);
  }
}
