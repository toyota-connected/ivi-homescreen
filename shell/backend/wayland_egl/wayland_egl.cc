/*
 * Copyright 2020-2022 Toyota Connected North America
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

#include "wayland_egl.h"
#include "logging/logging.h"

#include <wayland-egl.h>
#include <mutex>

#include <asio/post.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include "../gl_process_resolver.h"
#include "egl.h"
#include "engine.h"
#include "logging.h"
#include "profiling/frame_profile.h"
#include "shell/platform/homescreen/flutter_desktop_engine_state.h"
#include "shell/platform/homescreen/flutter_desktop_texture_registrar.h"
#include "task_runner.h"
#include "view/paint_region.h"
#include "view/platform_view_geometry.h"
#include "wayland/display.h"

#if BUILD_COMPOSITOR
#include <GLES2/gl2.h>
#endif

#if BUILD_BACKEND_WAYLAND_EGL_GBM
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <gbm.h>

#include <string>

// eglext.h may predate EGL_EXT_device_query; the value is fixed by the
// extension registry.
#ifndef EGL_DEVICE_EXT
#define EGL_DEVICE_EXT 0x322C
#endif
#endif

#if BUILD_HUD
#include "backend/hud/gl_hud.h"
#endif

struct FlutterDesktopEngineState;

WaylandEglBackend::WaylandEglBackend(Display* shell_display,
                                     struct wl_display* display,
                                     const uint32_t initial_width,
                                     const uint32_t initial_height,
                                     const bool debug_backend,
                                     const bool enable_impeller,
                                     const int buffer_size,
                                     const uint32_t msaa_samples)
    : Egl(display,
          buffer_size,
          debug_backend,
          BUILD_COMPOSITOR ? 0 : msaa_samples),
      Backend(),
      m_initial_width(initial_width),
      m_initial_height(initial_height),
      m_partial_repaint_enabled(!enable_impeller) {
#if BUILD_COMPOSITOR
  m_msaa_samples = msaa_samples;
  m_impeller = enable_impeller;
#endif
  if (enable_impeller) {
    ihs::log::info(
        "[WaylandEglBackend] Impeller renderer active — partial repaint "
        "disabled; presenting full frames");
  }
  if (shell_display != nullptr) {
    // The wp_presentation global + vsync feedback machinery live in the
    // Display-owned provider; the backend forwards to it. Usable() reports
    // whether the compositor advertised wp_presentation with a compatible
    // clock.
    vsync_ = shell_display->GetVsyncProvider();
    if (vsync_ != nullptr) {
      vsync_->SetPresentationTracker(presentation_);
    }
    if (vsync_ != nullptr && !vsync_->Usable()) {
      ihs::log::info(
          "[WaylandEglBackend] wp_presentation unusable — vsync_callback "
          "disabled, falling back to engine wall-clock scheduler");
    }
  }
}

WaylandEglBackend::~WaylandEglBackend() {
  if (vsync_ != nullptr) {
    vsync_->SetPresentationTracker(nullptr);
  }
  // Platform-view frees no present ran, while the context is current.
  {
    const std::lock_guard<std::mutex> lock(m_deferred_destroy_mu);
    if (!m_deferred_destroys.empty()) {
      MakeCurrent();
    }
  }
  RunDeferredDestroys();
#if BUILD_HUD
  // Tear the HUD down with the GL context current so imgui's glDelete* land on
  // a live context (the Egl base — destroyed after this — still owns it).
  if (hud_) {
    MakeCurrent();
    hud_.reset();
  }
#endif
#if BUILD_BACKEND_WAYLAND_EGL_GBM
  if (m_gbm_device != nullptr) {
    gbm_device_destroy(m_gbm_device);
    m_gbm_device = nullptr;
  }
  if (m_gbm_fd >= 0) {
    close(m_gbm_fd);
    m_gbm_fd = -1;
  }
#endif
}

#if BUILD_BACKEND_WAYLAND_EGL_GBM
namespace {

// EGL_EXT_device_query / EGL_EXT_device_drm{,_render_node}. Spelled out here so
// the backend builds against an egl.h that predates them; the entry points are
// resolved at runtime and absence just means the scan below runs instead.
constexpr EGLint kDrmDeviceFileExt = 0x3233;
constexpr EGLint kDrmRenderNodeFileExt = 0x3377;
using QueryDisplayAttribFn = EGLBoolean (*)(EGLDisplay, EGLint, intptr_t*);
using QueryDeviceStringFn = const char* (*)(void*, EGLint);

// The node the EGL display renders on, or an empty string. Asking EGL rather
// than guessing keeps the allocator and the GL context on one device; a buffer
// from the wrong node imports as garbage or not at all.
std::string EglRenderNode(EGLDisplay display) {
  const auto query_attrib = reinterpret_cast<QueryDisplayAttribFn>(
      eglGetProcAddress("eglQueryDisplayAttribEXT"));
  const auto query_string = reinterpret_cast<QueryDeviceStringFn>(
      eglGetProcAddress("eglQueryDeviceStringEXT"));
  if (query_attrib == nullptr || query_string == nullptr) {
    return {};
  }
  intptr_t device = 0;
  if (query_attrib(display, EGL_DEVICE_EXT, &device) == EGL_FALSE ||
      device == 0) {
    return {};
  }
  auto* dev = reinterpret_cast<void*>(device);
  // Prefer the render node: the primary node needs DRM master or an
  // authenticated fd, neither of which a Wayland client has.
  for (const EGLint name : {kDrmRenderNodeFileExt, kDrmDeviceFileExt}) {
    const char* path = query_string(dev, name);
    if (path != nullptr && path[0] != '\0') {
      return path;
    }
  }
  return {};
}

// Last resort when EGL will not name its device: the lowest-numbered render
// node. Right on a single-GPU board, a coin flip on anything else — hence the
// warning.
std::string FirstRenderNode() {
  DIR* dir = opendir("/dev/dri");
  if (dir == nullptr) {
    return {};
  }
  std::string best;
  while (const dirent* ent = readdir(dir)) {
    const std::string_view name(ent->d_name);
    if (name.rfind("renderD", 0) != 0) {
      continue;
    }
    if (best.empty() || name < std::string_view(best)) {
      best.assign(name);
    }
  }
  closedir(dir);
  return best.empty() ? std::string() : "/dev/dri/" + best;
}

}  // namespace

void WaylandEglBackend::EnsureGbmDevice() const {
  if (m_gbm_probed) {
    return;
  }
  m_gbm_probed = true;

  std::string node = EglRenderNode(GetDisplay());
  if (node.empty()) {
    node = FirstRenderNode();
    if (!node.empty()) {
      ihs::log::warn(
          "[WaylandEglBackend] EGL would not name its DRM device; guessing {} "
          "for platform-view allocation",
          node);
    }
  }
  if (node.empty()) {
    ihs::log::info(
        "[WaylandEglBackend] no DRM render node — platform views fall back to "
        "GL texture export");
    return;
  }

  m_gbm_fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
  if (m_gbm_fd < 0) {
    ihs::log::warn("[WaylandEglBackend] open({}) failed: {}", node,
                   strerror(errno));
    return;
  }
  m_gbm_device = gbm_create_device(m_gbm_fd);
  if (m_gbm_device == nullptr) {
    ihs::log::warn("[WaylandEglBackend] gbm_create_device({}) failed", node);
    close(m_gbm_fd);
    m_gbm_fd = -1;
    return;
  }
  ihs::log::info("[WaylandEglBackend] platform-view allocator on {}", node);
}
#endif  // BUILD_BACKEND_WAYLAND_EGL_GBM

#if BUILD_HUD
void WaylandEglBackend::MaybeRenderHud(const FlutterLayer** layers,
                                       size_t count) {
  if (!hud_checked_) {
    hud_checked_ = true;
    hud_enabled_ = std::getenv("IVI_HUD") != nullptr || hud_config_enable_;
  }
  if (!hud_enabled_ || hud_init_failed_) {
    return;
  }
  if (!hud_) {
    std::string err;
    hud_ = ihs::hud::GlHud::Create(err);  // GL context is current in present
    if (!hud_) {
      hud_init_failed_ = true;
      ihs::log::warn("[WaylandEglBackend] HUD unavailable ({})", err);
      return;
    }
    hud_->SetConfig(hud_config_);  // appearance from [hud] config
    hud_->SetOpen(true);           // config/IVI_HUD summons it open
    ihs::log::info("[WaylandEglBackend] debug HUD enabled");
  }

  // Rolling present-interval window for the fps/frame stats.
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
  const uint32_t refresh_ns = vsync_ != nullptr ? vsync_->RefreshPeriodNs() : 0;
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
                       /*dmabuf=*/false});
    }
  }

  hud_->Render(m_initial_width, m_initial_height, dt_s, stats, views);
}
#endif  // BUILD_HUD

FlutterRendererConfig WaylandEglBackend::GetRenderConfig() {
  FlutterRendererConfig config{};
  config.type = kOpenGL;
  config.open_gl.struct_size = sizeof(FlutterOpenGLRendererConfig);
  config.open_gl.make_current = [](void* user_data) -> bool {
    const auto state = static_cast<FlutterDesktopEngineState*>(user_data);
    return reinterpret_cast<WaylandEglBackend*>(
               state->view_controller->engine->GetBackend())
        ->MakeCurrent();
  };

  config.open_gl.clear_current = [](void* user_data) -> bool {
    const auto state = static_cast<FlutterDesktopEngineState*>(user_data);
    return reinterpret_cast<WaylandEglBackend*>(
               state->view_controller->engine->GetBackend())
        ->ClearCurrent();
  };

  config.open_gl.fbo_callback = [](void* /* user_data */) -> uint32_t {
    return 0;  // FBO0
  };

  config.open_gl.make_resource_current = [](void* user_data) -> bool {
    const auto state = static_cast<FlutterDesktopEngineState*>(user_data);
    return reinterpret_cast<WaylandEglBackend*>(
               state->view_controller->engine->GetBackend())
        ->MakeResourceCurrent();
  };

  config.open_gl.fbo_reset_after_present = false;

  config.open_gl.gl_proc_resolver = [](void* /* userdata */,
                                       const char* name) -> void* {
    return GlProcessResolver::GetInstance().process_resolver(name);
  };

  config.open_gl.gl_external_texture_frame_callback =
      [](void* userdata, const int64_t texture_id, const size_t width,
         const size_t height, FlutterOpenGLTexture* texture_out) -> bool {
    const auto state = static_cast<FlutterDesktopEngineState*>(userdata);
    return PopulateExternalGlTextureFrame(
        state->texture_registrar.get(), texture_id, width, height, texture_out);
  };

  config.open_gl.present_with_info =
      [](void* userdata, const FlutterPresentInfo* info) -> bool {
    const auto state = static_cast<FlutterDesktopEngineState*>(userdata);
    auto* b = reinterpret_cast<WaylandEglBackend*>(
        state->view_controller->engine->GetBackend());
    b->RunDeferredDestroys();

    // Request wp_presentation feedback before the swap so it binds to
    // THIS commit. No-op when wp_presentation isn't usable.
    b->RequestPresentationFeedback();

    static const bool profile_enabled =
        profiling::FrameProfile::Enabled("IVI_WL_PROFILE");

    // Decide the swap mechanism (and do the cheap damage bookkeeping) BEFORE
    // timing, so the measured interval reflects only the swap-call block time
    // — the quantity the swap-interval setting moves — not RectToInts / damage
    // map work.
    bool use_damage_swap = false;
    std::array<EGLint, 4> frame_rects{};
    // Partial repaint is bypassed under Impeller (see engine_switches.h):
    // present a full frame and skip the damage bookkeeping entirely.
    if (b->m_partial_repaint_enabled &&
        info->struct_size == sizeof(FlutterPresentInfo)) {
      // Existing-damage storage is held by value in m_existing_damage_map;
      // populate_existing_damage rewrites the entry in place on every call,
      // so no per-frame free is required here.
      if (b->GetSetDamageRegion() && info->buffer_damage.damage) {
        // Set the buffer damage as the damage region.
        auto buffer_rects = b->RectToInts(info->buffer_damage.damage[0]);
        b->GetSetDamageRegion()(b->GetDisplay(), b->m_egl_surface,
                                buffer_rects.data(), 1);
      }
      if (info->frame_damage.damage) {
        // Add frame damage to damage history
        b->m_damage_history.push_back(info->frame_damage.damage[0]);
        if (b->m_damage_history.size() > kMaxHistorySize) {
          b->m_damage_history.pop_front();
        }
        if (b->GetSwapBuffersWithDamage()) {
          frame_rects = b->RectToInts(info->frame_damage.damage[0]);
          use_damage_swap = true;
        }
      }
    }

    const uint64_t t0 =
        profile_enabled ? LibFlutterEngine->GetCurrentTime() : 0;
    bool result;
    if (use_damage_swap) {
      // Swap buffers with frame damage.
      result = b->GetSwapBuffersWithDamage()(
          b->GetDisplay(), b->m_egl_surface,
          const_cast<int*>(frame_rects.data()), 1);
    } else {
      // Full repaint: invalid present info, no frame damage, or the
      // partial-repaint extension wasn't provided.
      result = b->SwapBuffers();
    }
    if (profile_enabled) {
      b->RecordSwapDuration(LibFlutterEngine->GetCurrentTime() - t0);
    }
    return result;
  };

  config.open_gl.populate_existing_damage =
      [](void* userdata, const intptr_t fbo_id,
         FlutterDamage* existing_damage) -> void {
    const auto state = static_cast<FlutterDesktopEngineState*>(userdata);
    auto* b = reinterpret_cast<WaylandEglBackend*>(
        state->view_controller->engine->GetBackend());

    // Reuse the per-fbo slot in the map. operator[] default-constructs the
    // FlutterRect on first use and returns a stable reference thereafter
    // (std::unordered_map keeps node addresses stable across insertions).
    FlutterRect& slot = b->m_existing_damage_map[fbo_id];
    slot = FlutterRect{0, 0, static_cast<double>(b->m_initial_width),
                       static_cast<double>(b->m_initial_height)};
    existing_damage->num_rects = 1;
    existing_damage->damage = &slot;

    // Under Impeller the partial-repaint path is bypassed: report the whole
    // surface as existing damage so the engine repaints the full frame rather
    // than clipping against buffer-age history the presented buffer never kept.
    if (!b->m_partial_repaint_enabled) {
      return;
    }

    // Given the FBO age, create existing damage region by joining
    // all frame damages since FBO was last used
    EGLint age;
    if (b->HasExtBufferAge()) {
      eglQuerySurface(b->GetDisplay(), b->m_egl_surface, EGL_BUFFER_AGE_EXT,
                      &age);
    } else {
      age = 4;  // Virtually no driver should have a swap chain
                // length > 4.
    }

    if (age > 1) {
      --age;
      // join up to (age - 1) last rects from damage history
      for (auto i = b->m_damage_history.rbegin();
           i != b->m_damage_history.rend() && age > 0; ++i, --age) {
        if (i == b->m_damage_history.rbegin()) {
          if (i != b->m_damage_history.rend()) {
            existing_damage->damage[0] = {i->left, i->top, i->right, i->bottom};
          }
        } else {
          JoinFlutterRect(&(existing_damage->damage[0]), *i);
        }
      }
    }
  };

  return config;
}

FlutterCompositor WaylandEglBackend::GetCompositorConfig() {
  FlutterCompositor compositor{};
  compositor.struct_size = sizeof(FlutterCompositor);
  compositor.user_data = this;

#if BUILD_COMPOSITOR
  // Engine reuses backing stores across frames when sizes match; the pool
  // mirrors that, so we allow caching.
  compositor.avoid_backing_store_cache = false;

  compositor.create_backing_store_callback =
      [](const FlutterBackingStoreConfig* config, FlutterBackingStore* out,
         void* ud) -> bool {
    return static_cast<WaylandEglBackend*>(ud)->CreateBackingStore(config, out);
  };

  compositor.collect_backing_store_callback =
      [](const FlutterBackingStore* store, void* ud) -> bool {
    return static_cast<WaylandEglBackend*>(ud)->CollectBackingStore(store);
  };

  // present_view_callback, not present_layers_callback: the engine refuses
  // FlutterEngineAddView with the latter, and an added view per wl_surface
  // (#963) is how this backend drives more than one output.
  compositor.present_view_callback =
      [](const FlutterPresentViewInfo* info) -> bool {
    return static_cast<WaylandEglBackend*>(info->user_data)->PresentView(info);
  };
#else
  compositor.avoid_backing_store_cache = true;
#endif

  return compositor;
}

VsyncCallback WaylandEglBackend::GetVsyncCallback() const {
  // The provider gates on wp_presentation being advertised, its clock being
  // CLOCK_MONOTONIC-compatible, and the IVI_WL_VSYNC=0 kill-switch. When not
  // usable, Flutter falls back to its internal wall-clock scheduler.
  if (vsync_ == nullptr || !vsync_->Usable()) {
    return nullptr;
  }
  return &VsyncTrampoline;
}

void WaylandEglBackend::VsyncTrampoline(void* user_data, const intptr_t baton) {
  // user_data is the FlutterDesktopEngineState* handed to
  // FlutterEngineInitialize. Recover the engine + backend from it; if either is
  // gone (shutdown race) we drop the baton — leaking is the documented cost of
  // an unresponded baton but the only safe option once the engine's torn down.
  auto* state = static_cast<FlutterDesktopEngineState*>(user_data);
  if (state == nullptr || state->view_controller == nullptr ||
      state->view_controller->engine == nullptr) {
    return;
  }
  auto* engine_obj = state->view_controller->engine;
  auto* backend = dynamic_cast<WaylandEglBackend*>(engine_obj->GetBackend());
  if (backend == nullptr) {
    return;
  }
  backend->SetVsyncBaton(engine_obj->GetFlutterEngine(), baton);
}

void WaylandEglBackend::SetVsyncBaton(FLUTTER_API_SYMBOL(FlutterEngine) engine,
                                      const intptr_t baton) {
  if (vsync_ != nullptr) {
    vsync_->SubmitBaton(engine, baton);
  }
}

uint64_t WaylandEglBackend::RequestPresentationFeedback() {
  // Rasterizer thread, BEFORE eglSwapBuffers (which mints the wl_surface.commit
  // the feedback binds to). The provider no-ops when wp_presentation isn't
  // usable or no surface is attached yet.
  if (vsync_ != nullptr) {
    return vsync_->RequestFeedback();
  }
  return 0;
}

void WaylandEglBackend::FinishPresentation(const uint64_t serial,
                                           const bool swapped) {
  FinishPresentation(*presentation_, presentation_fallback_serial_, serial,
                     swapped);
}

void WaylandEglBackend::FinishPresentation(PresentationTracker& tracker,
                                           uint64_t& fallback_serial,
                                           const uint64_t serial,
                                           const bool swapped) {
  if (!swapped) {
    tracker.Discard();
    return;
  }
  if (serial != 0) {
    tracker.Commit(serial);
    return;
  }
  // No presentation feedback from the host: the swap is the best time there
  // is, with no claim about vblank or the hardware. Keyed apart from the
  // feedback serials, which count up from 1.
  const uint64_t key = (uint64_t{1} << 63U) | ++fallback_serial;
  tracker.Commit(key);
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  PresentationTime now;
  now.ust_ns = static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
               static_cast<uint64_t>(ts.tv_nsec);
  // Early: the swap is not proof the GPU has finished with the frame's
  // platform-view buffers, so their release waits a frame.
  tracker.PresentedEarly(key, now);
}

void WaylandEglBackend::AdoptRetires(ViewTarget& target) {
  for (auto& retire : target.presentation->Abandon()) {
    presentation_->NoteRetire(std::move(retire));
  }
}

#if BUILD_COMPOSITOR
void WaylandEglBackend::NoteSampled(
    const std::shared_ptr<ICompositorSurface>& surface,
    const ICompositorSurface::GlLayerTexture& texture) {
  // Into the tracker of the view being drawn: an added view's frames are
  // reported with its own swap (#965).
  PresentationTracker& tracker = PresentTracker();
  tracker.Note(surface->GetPresentationSink(), texture.frame,
               /*zero_copy=*/false);
  // The views' newest frames are taken now; this is the latch they aim at.
  // View 0's present only: its surface paces the producers.
  if (vsync_ != nullptr && m_present_primary) {
    vsync_->NoteLatch();
  }
  // Hand the producer its buffer back once this frame is off the host's hands
  // (presented, overtaken or discarded). The GL path has no plane to release
  // it, and a producer that waits on its release fence -- the eventfd the view
  // host handed it at submit -- otherwise waits out the fence's timeout every
  // frame. The frame just sampled, not the one it displaced: it stays bound
  // and is sampled again until a newer one arrives, and the producer's ring is
  // what makes returning it safe, the same as the drm-kms-egl path. A repeat
  // release of the same buffer finds nothing and costs nothing.
  const uint32_t buffer_id = texture.buffer_id;
  tracker.NoteRetire(
      [surface, buffer_id] { surface->OnScanoutRelease(buffer_id); });
  // Remembered so a release fence can be exported for this frame's draws once
  // they are all queued; see the PublishGlReleaseFence call after EndFrame.
  // Deduplicated: a view drawn as several layers is sampled several times and
  // needs one fence, not one per layer.
  if (std::find(frame_sampled_surfaces_.begin(), frame_sampled_surfaces_.end(),
                surface) == frame_sampled_surfaces_.end()) {
    frame_sampled_surfaces_.push_back(surface);
  }
}
#endif  // BUILD_COMPOSITOR

void WaylandEglBackend::StopVsyncMonitor() {
  // Called from FlutterView::~FlutterView before the engine destructs. The
  // provider cancels + drains any in-flight presentation feedback and drops the
  // parked baton (an unresponded baton is a documented leak, not a crash —
  // Flutter has already begun shutdown).
  if (vsync_ != nullptr) {
    vsync_->SetPresentationTracker(nullptr);
    vsync_->Stop();
  }

  // Session-aggregate eglSwapBuffers self-time (IVI_WL_PROFILE=1). This is the
  // metric the swap-interval setting moves: lower mean / fewer blocked swaps
  // means the rasterizer spent less time stalled in the swap.
  if (const auto& sw = swap_session_; sw.samples > 0) {
    ihs::log::info(
        "[WaylandEglBackend] swap session: n={} mean={}us max={}us "
        "blocked(>2ms)={} ({:.1f}%)",
        sw.samples, (sw.sum_ns / sw.samples) / 1000, sw.max_ns / 1000,
        sw.blocked, 100.0 * sw.blocked / static_cast<double>(sw.samples));
  }

  // NB: GPU / WSI resources (EGL surface, wl_egl_window, GL contexts,
  // EGLDisplay) are NOT torn down here. StopVsyncMonitor runs before the
  // engine is stopped, so the rasterizer thread may still be live and have a
  // context current; destroying them now races that thread. They are released
  // from ReleaseRenderSurfaces(), which FlutterView::~FlutterView calls after
  // the engine has been stopped and joined.
}

void WaylandEglBackend::ReleaseRenderSurfaces() {
  // Called from FlutterView::~FlutterView after Engine::Shutdown() has joined
  // every engine thread (so no rasterizer thread holds a context current) but
  // while m_wayland_window (the wl_surface) and m_display (the wl_display) are
  // still alive (so the EGL surface / WSI objects and the EGLDisplay are still
  // valid). This is the only safe point to release them. Idempotent via the
  // guards below plus Egl::ReleaseContexts().
#if BUILD_COMPOSITOR
  // The scratch blit FBO needs a current context; delete it before the
  // surface goes away.
  if (m_texture_blit_fbo_) {
    MakeCurrent();
    glDeleteFramebuffers(1, &m_texture_blit_fbo_);
    m_texture_blit_fbo_ = 0;
  }
#endif
  // eglDestroySurface must not run on a bound surface — unbind first.
  ClearCurrent();
  {
    const std::lock_guard<std::mutex> lock(m_view_targets_mu_);
    DestroyViewTargetsLocked();
  }
  if (m_egl_surface != EGL_NO_SURFACE) {
    eglDestroySurface(GetDisplay(), m_egl_surface);
    m_egl_surface = EGL_NO_SURFACE;
  }
  if (m_egl_window != nullptr) {
    wl_egl_window_destroy(m_egl_window);
    m_egl_window = nullptr;
  }
  // Destroy the GL contexts and terminate the display now, while no engine
  // thread is alive. (Egl::~Egl would otherwise run at member-destruction
  // time, after m_display has freed the wl_display the EGLDisplay wraps.)
  ReleaseContexts();
}

void WaylandEglBackend::RecordSwapDuration(const uint64_t swap_ns) {
  const auto accumulate = [swap_ns](SwapProfile& p) {
    p.sum_ns += swap_ns;
    if (swap_ns > p.max_ns) {
      p.max_ns = swap_ns;
    }
    if (swap_ns > kSwapBlockedNs) {
      ++p.blocked;
    }
    ++p.samples;
  };
  accumulate(swap_profile_);
  accumulate(swap_session_);

  // Flush a window every 60 swaps, mirroring the frame-interval profiler.
  if (auto& w = swap_profile_; w.samples >= 60) {
    // Debug, not info: repeats every window for the life of the process.
    ihs::log::debug(
        "[WaylandEglBackend] swap profile (n={}): mean={}us max={}us "
        "blocked(>2ms)={} ({:.1f}%)",
        w.samples, (w.sum_ns / w.samples) / 1000, w.max_ns / 1000, w.blocked,
        100.0 * w.blocked / static_cast<double>(w.samples));
    w = SwapProfile{};
  }
}

void WaylandEglBackend::Resize(size_t /* index */,
                               Engine* flutter_engine,
                               const int32_t width,
                               const int32_t height) {
  if (m_egl_window) {
    if (flutter_engine) {
      const auto result = flutter_engine->SetWindowSize(
          static_cast<size_t>(height), static_cast<size_t>(width));
      if (result != kSuccess) {
        ihs::log::error("Failed to set Flutter Engine Window Size");
      }
    }
    UpdateSize(width, height);
    wl_egl_window_resize(m_egl_window, width, height, 0, 0);
  }
}

void WaylandEglBackend::CreateSurface(size_t /* index */,
                                      wl_surface* surface,
                                      int32_t width,
                                      int32_t height) {
  UpdateSize(width, height);
  // Stash the wl_surface for per-commit wp_presentation_feedback requests.
  // EGL takes a reference internally via wl_egl_window_create — the
  // surface stays valid for the lifetime of the egl_window.
  m_wl_surface.store(surface, std::memory_order_release);
  if (vsync_ != nullptr) {
    vsync_->SetSurface(surface);
  }
  m_egl_window = wl_egl_window_create(surface, width, height);
  m_egl_surface = create_egl_surface(m_egl_window, nullptr);

  // Frame pacing is owned by the wp_presentation_feedback ->
  // FlutterEngineOnVsync path whenever it is active, so make eglSwapBuffers
  // non-blocking (swap interval 0) and avoid double-throttling the rasterizer
  // inside the swap. When that path is disabled (IVI_WL_VSYNC=0, or no
  // compatible presentation clock) the engine falls back to its wall-clock
  // scheduler and the swap interval is the only throttle, so keep the EGL
  // default of 1 there. Mirrors GetVsyncCallback()'s condition exactly so the
  // two never disagree.
  EGLint swap_interval = GetVsyncCallback() != nullptr ? 0 : 1;
  // IVI_WL_SWAP_INTERVAL=auto|0|1 forces the interval independent of the vsync
  // path, so it can be A/B'd (0 vs 1 with vsync held on) when measuring the
  // rasterizer swap-block time. "auto" (default) keeps the vsync-coupled value.
  if (const char* env = std::getenv("IVI_WL_SWAP_INTERVAL")) {
    if (std::string_view(env) == "0") {
      swap_interval = 0;
    } else if (std::string_view(env) == "1") {
      swap_interval = 1;
    }
    ihs::log::info("[WaylandEglBackend] IVI_WL_SWAP_INTERVAL={} -> interval {}",
                   env, swap_interval);
  }
  MakeCurrent();
  if (eglSwapInterval(GetDisplay(), swap_interval) != EGL_TRUE) {
    ihs::log::warn("[WaylandEglBackend] eglSwapInterval({}) failed",
                   swap_interval);
  } else {
    IHS_DEBUG("[WaylandEglBackend] eglSwapInterval set to {}", swap_interval);
  }
  ClearCurrent();
}

bool WaylandEglBackend::CreateViewSurface(const int64_t view_id,
                                          wl_surface* surface,
                                          const int32_t width,
                                          const int32_t height) {
#if BUILD_COMPOSITOR
  if (surface == nullptr || width <= 0 || height <= 0) {
    return false;
  }
  ViewTarget target;
  target.view_id = view_id;
  target.wl_surface = surface;
  target.window = wl_egl_window_create(surface, width, height);
  if (target.window == nullptr) {
    return false;
  }
  target.surface = create_egl_surface(target.window, nullptr);
  if (target.surface == EGL_NO_SURFACE) {
    wl_egl_window_destroy(target.window);
    return false;
  }
  target.width = static_cast<uint32_t>(width);
  target.height = static_cast<uint32_t>(height);
  {
    const std::lock_guard<std::mutex> lock(m_view_targets_mu_);
    if (const auto it = m_view_targets_.find(view_id);
        it != m_view_targets_.end()) {
      ihs::log::error("[WaylandEglBackend] view {} already has a surface",
                      view_id);
      eglDestroySurface(GetDisplay(), target.surface);
      wl_egl_window_destroy(target.window);
      return false;
    }
    m_view_targets_.emplace(view_id, target);
  }
  ihs::log::info("[WaylandEglBackend] view {}: {}x{} surface", view_id, width,
                 height);
  return true;
#else
  ihs::log::error(
      "[WaylandEglBackend] view {} needs a BUILD_COMPOSITOR build: the engine "
      "adds views only with present_view_callback",
      view_id);
  (void)surface;
  (void)width;
  (void)height;
  return false;
#endif
}

void WaylandEglBackend::ResizeView(const int64_t view_id,
                                   const int32_t width,
                                   const int32_t height) {
  if (width <= 0 || height <= 0) {
    return;
  }
  const std::lock_guard<std::mutex> lock(m_view_targets_mu_);
  const auto it = m_view_targets_.find(view_id);
  if (it == m_view_targets_.end() || it->second.window == nullptr) {
    return;
  }
  it->second.width = static_cast<uint32_t>(width);
  it->second.height = static_cast<uint32_t>(height);
  wl_egl_window_resize(it->second.window, width, height, 0, 0);
}

void WaylandEglBackend::DestroyViewSurface(const int64_t view_id) {
  const std::lock_guard<std::mutex> lock(m_view_targets_mu_);
  const auto it = m_view_targets_.find(view_id);
  if (it == m_view_targets_.end()) {
    return;
  }
  // Not bound anywhere: a present binds an added view's surface only under
  // this lock, and rebinds view 0's before it lets go.
  if (it->second.surface != EGL_NO_SURFACE) {
    eglDestroySurface(GetDisplay(), it->second.surface);
  }
  AdoptRetires(it->second);
  if (it->second.window != nullptr) {
    wl_egl_window_destroy(it->second.window);
  }
  m_view_targets_.erase(it);
}

void WaylandEglBackend::DestroyViewTargetsLocked() {
  for (auto& [id, target] : m_view_targets_) {
    AdoptRetires(target);
    if (target.surface != EGL_NO_SURFACE) {
      eglDestroySurface(GetDisplay(), target.surface);
    }
    if (target.window != nullptr) {
      wl_egl_window_destroy(target.window);
    }
  }
  m_view_targets_.clear();
}

#if 0  // TODO
int64_t WaylandEglBackend::AddTexture() {
  MakeTextureCurrent();

  /// Create Texture
  GLuint texture_id;
  glGenTextures(1, &texture_id);
  IHS_DEBUG("RegisterExternalTexture: {}", texture_id);

  /// check for danglers
  for (const auto& it : m_texture_registry) {
    if (it.first == texture_id) {
      DestroyTexture(texture_id);
      break;
    }
  }

  std::scoped_lock<std::mutex> lock(m_texture_mutex);
  m_texture_registry[texture_id] = std::make_unique<GL_TEXTURE_2D_DESC>();

  return texture_id;
}

void WaylandEglBackend::DestroyTexture(int64_t texture_id) {
  std::scoped_lock<std::mutex> lock(m_texture_mutex);
  m_texture_registry[texture_id].reset();
  m_texture_registry.erase(texture_id);
}

int64_t WaylandEglBackend::RegisterExternalTexture(
    FlutterDesktopTextureRegistrarRef /* texture_registrar */,
    const FlutterDesktopTextureInfo* texture_info) {
  int64_t result = -1;

  if (texture_info->type == kFlutterDesktopPixelBufferTexture) {
    ihs::log::error("RegisterExternalTexture: Pixel Buffer not implemented yet");
  } else if (texture_info->type == kFlutterDesktopGpuSurfaceTexture) {
    auto surface_texture = texture_info->gpu_surface_config;
    if (surface_texture.type != kFlutterDesktopGpuSurfaceTypeGlTexture2D) {
      ihs::log::error(
          "RegisterExternalTexture: kFlutterDesktopGpuSurfaceTypeGlTexture2D "
          "is only supported at this time");
      return result;
    }

    return AddTexture();
  }
  return result;
}

void WaylandEglBackend::UnregisterExternalTexture(
    FlutterDesktopTextureRegistrarRef texture_registrar,
    int64_t texture_id,
    void (*callback)(void* user_data),
    void* callback_context) {
  MakeTextureCurrent();
  // tear down texture_id here
  std::scoped_lock<std::mutex> lock(m_texture_mutex);
  m_texture_registry[texture_id] = std::make_unique<GL_TEXTURE_2D_DESC>();
  callback(callback_context);
  DestroyTexture(texture_id);
}

#endif  // TODO

void WaylandEglBackend::ScheduleDeferredDestroy(std::function<void()> fn) {
  if (!fn) {
    return;
  }
  const std::lock_guard<std::mutex> lock(m_deferred_destroy_mu);
  m_deferred_destroys.push_back(std::move(fn));
}

void WaylandEglBackend::RunDeferredDestroys() {
  std::vector<std::function<void()>> ready;
  {
    const std::lock_guard<std::mutex> lock(m_deferred_destroy_mu);
    ready.swap(m_deferred_destroys);
  }
  for (auto& fn : ready) {
    fn();
  }
}

bool WaylandEglBackend::TextureMakeCurrent() {
  return MakeTextureCurrent();
}

bool WaylandEglBackend::TextureClearCurrent() {
  return ClearCurrent();
}

bool WaylandEglBackend::GetEglContext(BackendEglContext* out) const {
  if (!out) {
    return false;
  }
  out->display = GetDisplay();
  out->config = GetConfig();
  // |m_texture_context| is created with the main render context as its
  // share_context, so a plugin context created with this as its own
  // share_context transitively shares GL objects with Flutter's raster
  // context.
  out->share_context = GetTextureContext();
  // Not a scanout allocator — there is no KMS plane here — but producers need
  // some way to mint dma-bufs the compositor can import, and exporting a GL
  // texture is not portable (panfrost rejects it). A gbm device on the render
  // node EGL is already using gives them one.
#if BUILD_BACKEND_WAYLAND_EGL_GBM
  EnsureGbmDevice();
  out->gbm_device = m_gbm_device;
#else
  out->gbm_device = nullptr;
#endif
  return out->display != EGL_NO_DISPLAY && out->share_context != EGL_NO_CONTEXT;
}

void WaylandEglBackend::JoinFlutterRect(FlutterRect* rect,
                                        const FlutterRect& additional_rect) {
  rect->left = std::min(rect->left, additional_rect.left);
  rect->top = std::min(rect->top, additional_rect.top);
  rect->right = std::max(rect->right, additional_rect.right);
  rect->bottom = std::max(rect->bottom, additional_rect.bottom);
}

#if BUILD_COMPOSITOR

namespace {
// user_data slot for the FlutterOpenGLBackingStore union. `kind` tags which
// pool owns the raw pointer so collect_backing_store_callback can return it.
enum class StoreKind : uint8_t { Fbo, Texture };

struct StoreBaton {
  WaylandEglBackend* backend;
  StoreKind kind;
  union {
    EglFboBackingStore* fbo_store;
    EglTextureBackingStore* tex_store;
  };
};
}  // namespace

void WaylandEglBackend::EnsureGlCapsProbed() {
  if (m_gl_caps_probed) {
    return;
  }
  m_gl_caps.Probe();
  m_gl_compositor = std::make_unique<GlCompositor>(&m_gl_caps);
  m_gl_caps_probed = true;

  // Under Skia the samples would cost memory and a resolve per frame for
  // nothing, and Skia, which wraps the store as single sample, does not
  // expect a multisampled framebuffer (SamplesFor).
  m_fbo_samples =
      EglFboBackingStore::SamplesFor(m_msaa_samples, m_gl_caps, m_impeller);
  if (m_msaa_samples > 1 && !m_impeller) {
    ihs::log::info(
        "MSAA: {} sample(s) requested; the backing store stays single sample "
        "under Skia, which anti-aliases on its own",
        m_msaa_samples);
  } else if (m_msaa_samples > 1 && m_fbo_samples == 0) {
    ihs::log::warn(
        "MSAA: {} sample(s) requested, but the GL has no multisample "
        "renderbuffers; rendering without",
        m_msaa_samples);
  } else if (m_msaa_samples > 1) {
    ihs::log::info("MSAA: backing store requested {} sample(s), using {}",
                   m_msaa_samples, m_fbo_samples);
  }
}

bool WaylandEglBackend::CreateBackingStore(
    const FlutterBackingStoreConfig* config,
    FlutterBackingStore* store_out) {
  EnsureGlCapsProbed();

  const auto w = static_cast<int32_t>(config->size.width);
  const auto h = static_cast<int32_t>(config->size.height);

  // Sized internal format preference — ES3 / OES_rgb8_rgba8 → sized, else
  // unsized. Same rule the backing store itself uses internally.
#if BUILD_EGL_TRANSPARENCY
  const GLenum color_internal =
      m_gl_caps.has_rgb8_rgba8 ? GL_RGBA8_OES : GL_RGBA;
#else
  const GLenum color_internal = m_gl_caps.has_rgb8_rgba8 ? GL_RGB8_OES : GL_RGB;
#endif

  store_out->struct_size = sizeof(FlutterBackingStore);
  store_out->type = kFlutterBackingStoreTypeOpenGL;

  // Stack-position heuristic: a store request whose dimensions match the
  // view's root size is the root Flutter layer — use an FBO we manage. Any
  // smaller request is an overlay; we hand the engine a bare texture and let
  // it wrap its own private FBO around it (saves us allocating depth/stencil
  // for overlays that typically don't need it, and the texture name is
  // directly sampleable by plugins that want to effect the overlay).
  if (IsRootSize(w, h)) {
    // Constant for the process lifetime, so the pool's {width,height} key
    // stays sufficient.
    auto store = m_fbo_pool.Acquire(w, h, &m_gl_caps, m_fbo_samples);
    auto* baton = new StoreBaton{this, StoreKind::Fbo, {}};
    baton->fbo_store = store.get();

    store_out->user_data = baton;
    store_out->open_gl.type = kFlutterOpenGLTargetTypeFramebuffer;
    store_out->open_gl.framebuffer.target = color_internal;
    store_out->open_gl.framebuffer.name = store->Framebuffer();
    store_out->open_gl.framebuffer.user_data = baton;
    store_out->open_gl.framebuffer.destruction_callback = [](void*) {};

    EglFboBackingStore* key = store.get();
    m_alive_stores_[key] = std::move(store);
    return true;
  }

  auto store = m_texture_pool.Acquire(w, h, &m_gl_caps);
  auto* baton = new StoreBaton{this, StoreKind::Texture, {}};
  baton->tex_store = store.get();

  store_out->user_data = baton;
  store_out->open_gl.type = kFlutterOpenGLTargetTypeTexture;
  store_out->open_gl.texture.target = GL_TEXTURE_2D;
  store_out->open_gl.texture.name = store->Texture();
  store_out->open_gl.texture.format = color_internal;
  store_out->open_gl.texture.user_data = baton;
  store_out->open_gl.texture.destruction_callback = [](void*) {};
  store_out->open_gl.texture.width = static_cast<size_t>(w);
  store_out->open_gl.texture.height = static_cast<size_t>(h);

  EglTextureBackingStore* key = store.get();
  m_alive_texture_stores_[key] = std::move(store);
  return true;
}

bool WaylandEglBackend::CollectBackingStore(const FlutterBackingStore* store) {
  auto* baton = static_cast<StoreBaton*>(store->user_data);
  if (!baton) {
    return false;
  }
  switch (baton->kind) {
    case StoreKind::Fbo: {
      const auto it = m_alive_stores_.find(baton->fbo_store);
      if (it != m_alive_stores_.end()) {
        m_fbo_pool.Release(std::move(it->second));
        m_alive_stores_.erase(it);
      }
      break;
    }
    case StoreKind::Texture: {
      const auto it = m_alive_texture_stores_.find(baton->tex_store);
      if (it != m_alive_texture_stores_.end()) {
        m_texture_pool.Release(std::move(it->second));
        m_alive_texture_stores_.erase(it);
      }
      break;
    }
  }
  delete baton;
  return true;
}

void WaylandEglBackend::CompositeLayer(const FlutterBackingStore* store,
                                       GLint dst_x,
                                       GLint dst_y,
                                       GLsizei dst_w,
                                       GLsizei dst_h,
                                       bool blend,
                                       const FlutterLayer* layer) {
  auto* baton = static_cast<StoreBaton*>(store->user_data);
  if (!baton) {
    ihs::log::error("WaylandEglBackend: present layer missing baton");
    return;
  }

  EnsureGlCapsProbed();

  if (baton->kind == StoreKind::Fbo) {
    auto* fbo = baton->fbo_store;
    // A multisample store cannot be sampled and cannot be blitted into a
    // multisampled window, so resolve it into its color texture first. Before
    // this existed the blit was the only thing that resolved, and it was
    // invalid as soon as the window carried samples too.
    GLuint src_fbo = fbo->Framebuffer();
    if (fbo->IsMultisampled()) {
      if (fbo->ResolveToTexture(&m_gl_caps)) {
        src_fbo = 0;  // the texture is the source now; take the quad path
      } else {
        ihs::log::error(
            "WaylandEglBackend: multisample resolve unavailable; the frame "
            "cannot be composited");
        return;
      }
    }
    if (blend && layer != nullptr &&
        DrawPaintedStore(fbo->ColorTexture(), fbo->Width(), fbo->Height(),
                         *layer)) {
      return;
    }
    m_gl_compositor->CompositeToDefault(src_fbo, fbo->ColorTexture(),
                                        fbo->Width(), fbo->Height(), dst_x,
                                        dst_y, dst_w, dst_h, blend);
    return;
  }

  // Texture subtype: the engine wrapped our texture in its own private FBO
  // during rendering. For the compositor we either (a) attach the texture to
  // a scratch FBO and use the blit path, or (b) use the quad path directly.
  // Favor the blit path when available since it's a fixed-function copy.
  auto* tex = baton->tex_store;
  if (blend && layer != nullptr &&
      DrawPaintedStore(tex->Texture(), tex->Width(), tex->Height(), *layer)) {
    return;
  }
  if (!blend && m_gl_caps.has_blit_framebuffer) {
    if (!m_texture_blit_fbo_) {
      glGenFramebuffers(1, &m_texture_blit_fbo_);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, m_texture_blit_fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           tex->Texture(), 0);
    m_gl_compositor->CompositeToDefault(m_texture_blit_fbo_, tex->Texture(),
                                        tex->Width(), tex->Height(), dst_x,
                                        dst_y, dst_w, dst_h, blend);
    // Leave the attachment in place — rebinding before next composite is
    // cheaper than detaching every frame.
  } else {
    // Quad path doesn't need a scratch FBO; pass 0. This is the only path
    // that supports alpha blending.
    m_gl_compositor->CompositeToDefault(0, tex->Texture(), tex->Width(),
                                        tex->Height(), dst_x, dst_y, dst_w,
                                        dst_h, blend);
  }
}

bool WaylandEglBackend::DrawPaintedStore(const GLuint tex,
                                         const GLsizei tex_w,
                                         const GLsizei tex_h,
                                         const FlutterLayer& layer) {
  if (tex_w != static_cast<GLsizei>(layer.size.width) ||
      tex_h != static_cast<GLsizei>(layer.size.height)) {
    return false;
  }
  const std::optional<std::vector<RectI>> painted =
      PaintRects(layer, tex_w, tex_h);
  if (!painted) {
    return false;
  }
  const auto ox = static_cast<GLint>(layer.offset.x);
  const auto oy = static_cast<GLint>(layer.offset.y);
  for (const RectI& r : *painted) {
    // FBO 0 is bottom-left origin, and so is the store: its first row is the
    // picture's bottom.
    m_gl_compositor->CompositeLayerToFbo(
        0, tex, /*external=*/false, FlipRows(UvForRect(r, tex_w, tex_h)),
        ox + r.x, static_cast<GLint>(m_present_height) - (oy + r.y) - r.h, r.w,
        r.h, /*blend=*/true, /*opaque=*/false);
  }
  return true;
}

bool WaylandEglBackend::BlitBackingStoreToWindow(
    const FlutterBackingStore* store) {
  auto* baton = static_cast<StoreBaton*>(store->user_data);
  if (!baton) {
    ihs::log::error("WaylandEglBackend: present layer missing baton");
    return false;
  }
  const GLsizei w = (baton->kind == StoreKind::Fbo) ? baton->fbo_store->Width()
                                                    : baton->tex_store->Width();
  const GLsizei h = (baton->kind == StoreKind::Fbo)
                        ? baton->fbo_store->Height()
                        : baton->tex_store->Height();
  CompositeLayer(store, 0, 0, w, h);
#if BUILD_HUD
  if (m_present_primary) {
    MaybeRenderHud(nullptr, 0);  // fast path: single backing store, no PVs
  }
#endif
  return SwapPresentSurface();
}

bool WaylandEglBackend::PresentLayers(const FlutterLayer** layers,
                                      size_t count) {
  // A disposed platform view's GL imports, freed with this present's context
  // current. Freed on the platform thread instead, with no context, the
  // textures stayed, and the driver kept each one's dma-buf open.
  RunDeferredDestroys();
  // Request wp_presentation feedback before the swap so it binds to THIS
  // commit. Both the fast path (BlitBackingStoreToWindow) and the general
  // path below end in eglSwapBuffers, and both want feedback — do it once
  // here at the entry so the request and the commit are not interleaved
  // with anything else on the wl_display proxy queue.
  // An added view's feedback reports its display's clock and nothing else:
  // view 0's surface is the one the vsync follows. Its platform-view frames
  // are reported at its swap, through its own tracker.
  uint64_t feedback = 0;
  PresentTracker().Discard();
  if (m_present_primary) {
    feedback = RequestPresentationFeedback();
  } else if (vsync_ != nullptr && m_present_target != nullptr) {
    vsync_->RequestViewFeedback(m_present_target->wl_surface,
                                m_present_target->view_id);
  }

  // Fast path: a single Flutter-rendered layer, no platform views.
  if (count == 1 && layers[0]->type == kFlutterLayerContentTypeBackingStore &&
      layers[0]->backing_store) {
    return BlitBackingStoreToWindow(layers[0]->backing_store);
  }

  // General path: each Flutter layer is blitted onto the window, each platform
  // view is dispatched to its registered ICompositorSurface.

  // Clear the window backbuffer before compositing. Without this, stale
  // pixels from the driver's swapchain rotation remain wherever no opaque
  // layer covers them — visible as trails behind a moving platform view
  // when the Flutter overlay is mostly transparent.
  //
  // Alpha=0 so regions left uncovered by any composited layer fall through
  // to the Wayland compositor. The surface has no wl_surface_set_opaque_region
  // set by default, and the EGL config has EGL_ALPHA_SIZE=8, so per-pixel
  // alpha is honored downstream.
  //
  // Skip the clear when the first composited layer is a window-sized
  // BackingStore at offset (0,0): its blend=false path overwrites the
  // entire FBO 0, so the upfront clear's pixels are immediately discarded.
  // PlatformView layers ahead of any BackingStore disqualify the skip
  // because their cutouts may not be covered by any later layer.
  bool first_layer_covers_window = false;
  for (size_t i = 0; i < count; ++i) {
    const FlutterLayer* layer = layers[i];
    if (!layer) {
      continue;
    }
    if (layer->type == kFlutterLayerContentTypeBackingStore &&
        layer->backing_store) {
      first_layer_covers_window =
          layer->offset.x == 0.0 && layer->offset.y == 0.0 &&
          static_cast<uint32_t>(layer->size.width) == m_present_width &&
          static_cast<uint32_t>(layer->size.height) == m_present_height;
      break;
    }
    if (layer->type == kFlutterLayerContentTypePlatformView) {
      break;
    }
  }

  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (!first_layer_covers_window) {
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
  }

  // Enter frame-batched compositor mode so each quad-path composite skips
  // the program/VBO/attrib setup that's invariant across layers within a
  // frame. Matched by EndFrame after the loop. Probe caps up front so
  // m_gl_compositor is constructed.
  EnsureGlCapsProbed();
  m_gl_compositor->BeginFrame();

  bool ok = true;
  // Engine emits layers bottom-to-top. The first composited layer lands on
  // the window backbuffer with an opaque copy; every subsequent layer is an
  // overlay whose transparent pixels must preserve what's underneath, so it
  // has to alpha-blend rather than overwrite. Without this, a Flutter
  // overlay backing store (mostly alpha-0 around platform view cutouts)
  // paints black over the platform view textures we just drew.
  bool composited_any = false;
  for (size_t i = 0; i < count; ++i) {
    const FlutterLayer* layer = layers[i];
    if (!layer) {
      continue;
    }
    const bool blend = composited_any;
    if (layer->type == kFlutterLayerContentTypeBackingStore &&
        layer->backing_store) {
      const auto dx = static_cast<GLint>(layer->offset.x);
      const auto dy = static_cast<GLint>(layer->offset.y);
      const auto dw = static_cast<GLsizei>(layer->size.width);
      const auto dh = static_cast<GLsizei>(layer->size.height);
      CompositeLayer(layer->backing_store, dx, dy, dw, dh, blend, layer);
      composited_any = true;
    } else if (layer->type == kFlutterLayerContentTypePlatformView &&
               layer->platform_view) {
      const auto composed = MutationStack::Compose(layer->platform_view);
      // Opacity, every transform and every clip are drawn below, up to
      // ClipShapes::kMax clips that are not rects on screen; past that,
      // some are drawn as their bounding boxes.
      if (!(composed.clip_exact && composed.rounded_clip_exact) &&
          !ihs::platform_view::ClipShapesIn(composed)) {
        ihs::log::debug(
            "EGL compositor: platform view {} has more clips that are not "
            "rects on screen than the compositor draws; some are drawn as "
            "their bounding boxes",
            layer->platform_view->identifier);
      }
      // Snapshot the shared_ptr under the lock, drop the lock before the
      // OnPresent callback. Holding the mutex across plugin GL work would
      // serialize register/unregister with rendering.
      std::shared_ptr<ICompositorSurface> surface_sp;
      {
        std::lock_guard<std::mutex> lock(m_compositor_surfaces_mu_);
        const auto it =
            m_compositor_surfaces.find(layer->platform_view->identifier);
        if (it != m_compositor_surfaces.end()) {
          surface_sp = it->second;
        }
      }
      if (surface_sp) {
        auto& surface = *surface_sp;
        ok = surface.OnPresent(layer) && ok;
        // A single layer drawn whole across the view keeps the path a plugin
        // texture always took, blit fast path included. Anything else --
        // several layers, or one cropped, placed within the view, rotated or
        // opaque -- is drawn layer by layer. Plugins that handle their own
        // presentation (legacy wl_subsurface path, etc.) expose no texture.
        const bool one_layer = surface.GetLayerCount() == 1;
        const ICompositorSurface::GlLayerTexture first =
            one_layer ? surface.GetLayerGlTexture(0)
                      : ICompositorSurface::GlLayerTexture{};
        // A clipped, rounded, translucent or transformed view is drawn layer
        // by layer too: that path crops each layer to the clip, cuts its
        // corners, draws it at the opacity and through the view's transform.
        // A transformed view's clips are tested against where it really is.
        const std::optional<ihs::platform_view::TransformedView> transformed =
            ihs::platform_view::TransformedViewOf(*layer, PresentPixelRatio());
        const std::optional<RectI> clip =
            transformed ? transformed->clip
                        : ihs::platform_view::ClipRectOf(*layer);
        const std::optional<RoundedRect> rounded =
            transformed ? transformed->rounded
                        : ihs::platform_view::RoundedClipOf(*layer);
        // Clips that are not rects on screen, drawn as shapes.
        const std::optional<ClipShapes> shapes =
            ihs::platform_view::ClipShapesOf(*layer);
        const float alpha = ihs::platform_view::OpacityOf(*layer);
        if (first.name != 0 && first.geometry.IsWhole() &&
            !first.geometry.opaque && !clip && !rounded && !shapes &&
            alpha >= 1.0f && !transformed) {
          NoteSampled(surface_sp, first);
          EnsureGlCapsProbed();
          const auto tex = first.name;
          const auto sw = first.width;
          const auto sh = first.height;
          const auto dx = static_cast<GLint>(layer->offset.x);
          const auto dw = static_cast<GLsizei>(layer->size.width);
          const auto dh = static_cast<GLsizei>(layer->size.height);
          // layer->offset.y is Flutter top-left-origin; the default GL
          // framebuffer is bottom-left-origin. Convert so the plugin texture
          // lands where Flutter's overlay markers are drawn.
          const auto dy = static_cast<GLint>(m_present_height) -
                          static_cast<GLint>(layer->offset.y) - dh;
          // Orientation: FBO 0 on Wayland uses standard GL window NDC.
          // GL-native plugin textures (bottom-first memory) sample correctly
          // with no flip. Plugins that produce top-first textures (NV12
          // dmabuf, pre-flipped YUV shader) opt into a sampler V-invert by
          // overriding ICompositorSurface::TextureIsTopFirst() → true.
          const bool flip_y = first.top_first;
          // An external texture cannot be attached to an FBO or blitted; it
          // has to go through the external sampler.
          const bool external = first.external;
          if (!external && !blend && m_gl_caps.has_blit_framebuffer) {
            if (!m_texture_blit_fbo_) {
              glGenFramebuffers(1, &m_texture_blit_fbo_);
            }
            glBindFramebuffer(GL_FRAMEBUFFER, m_texture_blit_fbo_);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                   GL_TEXTURE_2D, tex, 0);
            m_gl_compositor->CompositeToDefault(m_texture_blit_fbo_, tex, sw,
                                                sh, dx, dy, dw, dh, blend,
                                                flip_y);
          } else {
            m_gl_compositor->CompositeToDefault(0, tex, sw, sh, dx, dy, dw, dh,
                                                blend, flip_y, external);
          }
          composited_any = true;
        } else {
          // A transformed view is given in its own pixels, with the map that
          // takes them to the output.
          const RectI view =
              transformed ? RectI{0, 0, transformed->width, transformed->height}
                          : RectI{static_cast<int32_t>(layer->offset.x),
                                  static_cast<int32_t>(layer->offset.y),
                                  static_cast<int32_t>(layer->size.width),
                                  static_cast<int32_t>(layer->size.height)};
          // Layer 0 was imported above for a one-layer surface; draw that
          // frame rather than importing over it.
          if (m_gl_compositor->CompositeSurfaceLayers(
                  0, surface, view, static_cast<GLint>(m_present_height),
                  /*target_top_first=*/false, blend,
                  [this,
                   &surface_sp](const ICompositorSurface::GlLayerTexture& t) {
                    NoteSampled(surface_sp, t);
                  },
                  one_layer ? &first : nullptr, /*rotation=*/nullptr,
                  clip ? &*clip : nullptr, alpha, rounded ? &*rounded : nullptr,
                  transformed ? &transformed->map : nullptr,
                  shapes ? &*shapes : nullptr) > 0) {
            composited_any = true;
          }
        }
      } else {
        ihs::log::warn(
            "EGL compositor: platform view {} has no registered compositor "
            "surface",
            layer->platform_view->identifier);
      }
    }
  }

  m_gl_compositor->EndFrame();
  // Every draw that sampled a platform view is queued by now, so one fence
  // exported here covers all of them. A producer on an explicit-sync grant
  // gets this instead of the per-slot eventfd and can wait on it in the GPU
  // (#720); the eventfd still backs the implicit paths and any display that
  // cannot export a fence. Context is current and the surfaces are the ones
  // NoteSampled collected during the loop above.
  for (const auto& s : frame_sampled_surfaces_) {
    s->PublishGlReleaseFence();
  }
  frame_sampled_surfaces_.clear();
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (!m_present_primary) {
    const bool swapped = SwapPresentSurface();
    FinishPresentation(*m_present_target->presentation,
                       m_present_target->presentation_serial, 0, swapped);
    return swapped && ok;
  }
#if BUILD_HUD
  MaybeRenderHud(layers, count);
#endif
  // The views were taken above, after the feedback was minted: tie the take to
  // this commit before the swap makes it.
  if (vsync_ != nullptr) {
    vsync_->BindLatch(feedback);
  }
  const bool swapped = SwapPresentSurface();
  FinishPresentation(feedback, swapped);
  return swapped && ok;
}

bool WaylandEglBackend::SwapPresentSurface() {
  return eglSwapBuffers(GetDisplay(), m_present_surface) == EGL_TRUE;
}

bool WaylandEglBackend::PresentView(const FlutterPresentViewInfo* info) {
  // Raster thread, with the engine's raster context current. One context
  // draws every view, so the draw surface is rebound to the view's before
  // its layers go down, and back to view 0's after: Egl::MakeCurrent only
  // binds when the context is not current at all, and would leave the last
  // added view's surface bound under view 0's next frame.
  EGLContext ctx = eglGetCurrentContext();
  if (info->view_id == 0) {
    m_present_surface = m_egl_surface;
    m_present_width = m_initial_width;
    m_present_height = m_initial_height;
    m_present_primary = true;
    if (eglGetCurrentSurface(EGL_DRAW) != m_egl_surface) {
      eglMakeCurrent(GetDisplay(), m_egl_surface, m_egl_surface, ctx);
    }
    return PresentLayers(info->layers, info->layers_count);
  }

  const std::lock_guard<std::mutex> lock(m_view_targets_mu_);
  const auto it = m_view_targets_.find(info->view_id);
  if (it == m_view_targets_.end() || it->second.surface == EGL_NO_SURFACE) {
    // Removed, or closed by the compositor, with a frame still in flight.
    return true;
  }
  ViewTarget& target = it->second;
  if (eglMakeCurrent(GetDisplay(), target.surface, target.surface, ctx) !=
      EGL_TRUE) {
    ihs::log::error("[WaylandEglBackend] view {}: eglMakeCurrent: 0x{:x}",
                    info->view_id, eglGetError());
    return false;
  }
  // Never block in this swap: the engine presents every view in one raster
  // turn, so a swap that waits for this surface's frame holds up the next
  // view's, and two such waits a frame halve the rate. View 0's surface
  // paces. The interval belongs to the surface bound when it is set, so it
  // is set here, the first time this one is.
  if (!target.interval_set) {
    if (eglSwapInterval(GetDisplay(), 0) != EGL_TRUE) {
      ihs::log::warn("[WaylandEglBackend] view {}: eglSwapInterval(0) failed",
                     info->view_id);
    }
    target.interval_set = true;
  }
  m_present_surface = target.surface;
  m_present_width = target.width;
  m_present_height = target.height;
  m_present_primary = false;
  m_present_target = &target;
  const bool ok = PresentLayers(info->layers, info->layers_count);
  m_present_target = nullptr;
  m_present_primary = true;
  eglMakeCurrent(GetDisplay(), m_egl_surface, m_egl_surface, ctx);
  return ok;
}

void WaylandEglBackend::RegisterCompositorSurface(
    FlutterPlatformViewIdentifier id,
    std::shared_ptr<ICompositorSurface> surface) {
  std::lock_guard<std::mutex> lock(m_compositor_surfaces_mu_);
  m_compositor_surfaces[id] = std::move(surface);
}

void WaylandEglBackend::UnregisterCompositorSurface(
    FlutterPlatformViewIdentifier id) {
  std::lock_guard<std::mutex> lock(m_compositor_surfaces_mu_);
  m_compositor_surfaces.erase(id);
}

void WaylandEglBackend::ResizeCompositorSurface(
    FlutterPlatformViewIdentifier id,
    int32_t width,
    int32_t height) {
  // Snapshot the shared_ptr under the lock, drop the lock before calling
  // OnResize — the callback may re-enter (e.g., post a render task) and
  // should not hold the registry mutex.
  std::shared_ptr<ICompositorSurface> surface;
  {
    std::lock_guard<std::mutex> lock(m_compositor_surfaces_mu_);
    const auto it = m_compositor_surfaces.find(id);
    if (it == m_compositor_surfaces.end()) {
      return;
    }
    surface = it->second;
  }
  if (surface) {
    surface->OnResize(width, height);
  }
}

#endif  // BUILD_COMPOSITOR
