// Copyright 2020 Toyota Connected North America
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

#include "window.h"
#include "logging/logging.h"

#include <utility>

#include <sys/mman.h>
#include <unistd.h>

#include <cstring>

#include <cmath>

#include "display.h"
#include "engine.h"
#include "fractional_scale_v1_client.hpp"
#include "shutdown_flag.h"
#include "view/display_metadata.h"
#include "view/flutter_view.h"
#include "viewporter_client.hpp"

// wp_fractional_scale_v1 listener. Owns the proxy; forwards preferred_scale
// (in 120ths) to the window as a double. Lives behind a unique_ptr so the
// generated header stays out of window.h.
struct WaylandWindow::FractionalScale final
    : fractional_scale_v1::client::CWpFractionalScaleV1<
          WaylandWindow::FractionalScale> {
  explicit FractionalScale(WaylandWindow& window, wl_proxy* proxy)
      : m_window(window) {
    _SetProxy(proxy);
  }
  ~FractionalScale() override { Destroy(); }
  FractionalScale(const FractionalScale&) = delete;
  FractionalScale& operator=(const FractionalScale&) = delete;

  void OnPreferredScale(const uint32_t scale_120ths) override {
    if (scale_120ths != 0) {
      m_window.ApplyScale(static_cast<int32_t>(scale_120ths));
    }
  }

 private:
  WaylandWindow& m_window;
};

WaylandWindow::WaylandWindow(const size_t index,
                             std::shared_ptr<Display> display,
                             const std::string& type,
                             wl_output* output,
                             const uint32_t output_index,
                             std::string app_id,
                             const bool fullscreen,
                             const int32_t width,
                             const int32_t height,
                             const double pixel_ratio,
                             const uint32_t activation_area_x,
                             const uint32_t activation_area_y,
                             const uint32_t activation_area_width,
                             const uint32_t activation_area_height,
                             Backend* backend,
                             const uint32_t ivi_surface_id,
                             FlutterView* view,
                             const int64_t view_id)
    : m_index(index),
      m_display(std::move(display)),
      m_wl_output(output),
      m_output_index(output_index),
      m_flutter_engine(nullptr),
      m_pixel_ratio(pixel_ratio),
      m_view(view),
      m_view_id(view_id),
      m_backend(backend),
      m_ivi_surface_id(ivi_surface_id),
      m_fullscreen(fullscreen),
      m_geometry({width, height}),
      m_activation_area({activation_area_x, activation_area_y,
                         activation_area_width, activation_area_height}),
      m_window_size({width, height}),
      m_type(get_window_type(type)),
      m_app_id(std::move(app_id)) {  // disable vsync
  IHS_TRACE("({}) + WaylandWindow()", m_index);

  m_base_surface = wl_compositor_create_surface(m_display->GetCompositor());
  wl_surface_add_listener(m_base_surface, &m_base_surface_listener, this);

  // Scale plumbing. Prefer wp_fractional_scale_v1 (compositor resolves the
  // per-surface scale, fractional values possible); its preferred_scale
  // event arrives after the first commit, so seed with the integer
  // wl_output scale either way. The viewport (when available) lets the
  // buffer be any size while the surface keeps its logical size — required
  // for fractional, and harmless for integer scales.
  m_viewport = m_display->CreateViewport(m_base_surface);
  if (auto* fs = m_display->CreateFractionalScale(m_base_surface);
      fs != nullptr && m_viewport != nullptr) {
    // Fractional scales are only representable through a viewport; without
    // wp_viewporter fall back to the integer path.
    m_fractional_scale = std::make_unique<FractionalScale>(*this, fs);
  } else if (fs != nullptr) {
    wl_proxy_destroy(fs);
  }
  // Initial integer buffer scale from the placed output (N -> N*120).
  m_scale_120 = std::max(1, m_display->GetBufferScale(m_output_index)) *
                ivi::ScalePolicy::kUnityScale120;
  m_scale = ivi::ScalePolicy::CanvasScale(m_scale_120);

  // Assign the surface its role via the active compositor-protocol shell
  // (xdg / agl / ivi / simple).
  ivi::WindowConfig cfg;
  switch (m_type) {
    case WINDOW_BG:
      cfg.role = ivi::SurfaceRole::kBackground;
      break;
    case WINDOW_PANEL_TOP:
      cfg.role = ivi::SurfaceRole::kPanelTop;
      break;
    case WINDOW_PANEL_BOTTOM:
      cfg.role = ivi::SurfaceRole::kPanelBottom;
      break;
    case WINDOW_PANEL_LEFT:
      cfg.role = ivi::SurfaceRole::kPanelLeft;
      break;
    case WINDOW_PANEL_RIGHT:
      cfg.role = ivi::SurfaceRole::kPanelRight;
      break;
    case WINDOW_NORMAL:
    default:
      cfg.role = ivi::SurfaceRole::kNormal;
      break;
  }
  cfg.app_id = m_app_id;
  cfg.output = m_wl_output;
  cfg.output_index = m_output_index;
  cfg.fullscreen = m_fullscreen;
  cfg.width = m_geometry.width;
  cfg.height = m_geometry.height;
  cfg.ivi_surface_id = m_ivi_surface_id;
  cfg.on_configure = [this](const ivi::SurfaceConfigure& c) {
    // Refresh window-state flags from the compositor's configure (xdg only;
    // ivi/simple report all-false). These gate the sizing decision below.
    m_fullscreen = c.fullscreen;
    m_maximized = c.maximized;
    m_resize = c.resizing;
    m_activated = c.activated;
    const int32_t w = c.width;
    const int32_t h = c.height;
    if (w > 0 && h > 0) {
      if (!m_fullscreen && !m_maximized) {
        m_window_size.width = w;
        m_window_size.height = h;
      }
      m_geometry.width = w;
      m_geometry.height = h;
    } else if (!m_fullscreen && !m_maximized) {
      // (0,0) configure = "client picks size". Cap to the compositor's
      // configure_bounds hint (if known) or the output mode so we don't render
      // off-screen.
      int32_t cap_w = m_configure_bounds.width;
      int32_t cap_h = m_configure_bounds.height;
      if (cap_w <= 0 || cap_h <= 0) {
        const auto out = m_display->GetVideoModeSize(m_output_index);
        cap_w = out.first;
        cap_h = out.second;
      }
      int32_t target_w = m_window_size.width;
      int32_t target_h = m_window_size.height;
      if (cap_w > 0 && target_w > cap_w) {
        target_w = cap_w;
      }
      if (cap_h > 0 && target_h > cap_h) {
        target_h = cap_h;
      }
      m_geometry.width = target_w;
      m_geometry.height = target_h;
    }
    m_wait_for_configure = false;
    // Geometry may have changed: refresh the mapping, resize in buffer px.
    DeclareSurfaceMapping();
    ResizeTarget();
  };
  cfg.on_close = [this]() {
    if (m_view_id == 0) {
      HandleCompositorClose(m_index);
    } else {
      CloseAddedView();
    }
  };

  auto& shell = m_display->ActiveShell();
  m_shell_surface = shell.CreateSurface(m_base_surface, cfg);

  // xdg-family surfaces gate startup on the first configure; ivi/simple do not.
  const auto shell_name = shell.Name();
  m_wait_for_configure = (shell_name == "xdg" || shell_name == "agl");

  wl_surface_commit(m_base_surface);

  // AGL window management (set_background / set_panel / activation region) must
  // follow the first commit. Only AglShell exposes a WindowManager facet.
  if (auto* wm = shell.WindowManager()) {
    switch (m_type) {
      case WINDOW_BG: {
        wm->SetBackground(m_base_surface, m_output_index);
        // The activation area is the region the compositor reserves for app
        // content on the background; the AGL shell wants it set before `ready`.
        //
        // Only sent when one was configured. agl-compositor accepts an area
        // only while it is strictly smaller than the output, so substituting
        // the full view extent for an unset area asks for something it always
        // refuses -- it logs "Invalid activation-area position" and falls back
        // to its own default. All-zero is how the protocol says "unset", and
        // that default is the thing the substitution was reaching for anyway.
        if (m_activation_area.x != 0 || m_activation_area.y != 0 ||
            m_activation_area.width != 0 || m_activation_area.height != 0) {
          wm->SetActivationArea(m_activation_area.x, m_activation_area.y,
                                m_activation_area.width,
                                m_activation_area.height, m_output_index);
        }
        break;
      }
      case WINDOW_PANEL_TOP:
        wm->SetPanel(m_base_surface, ivi::SurfaceRole::kPanelTop,
                     m_output_index);
        break;
      case WINDOW_PANEL_BOTTOM:
        wm->SetPanel(m_base_surface, ivi::SurfaceRole::kPanelBottom,
                     m_output_index);
        break;
      case WINDOW_PANEL_LEFT:
        wm->SetPanel(m_base_surface, ivi::SurfaceRole::kPanelLeft,
                     m_output_index);
        break;
      case WINDOW_PANEL_RIGHT:
        wm->SetPanel(m_base_surface, ivi::SurfaceRole::kPanelRight,
                     m_output_index);
        break;
      default:
        break;
    }
  }

  // this makes the start-up from the beginning with the correction dimensions
  // like starting as maximized/fullscreen, rather than starting up as floating
  // width, height then performing a resize
  while (m_wait_for_configure) {
    wl_display_dispatch(m_display->GetDisplay());

    /* wait until xdg_surface::configure ACKs the new dimensions */
    if (m_wait_for_configure)
      continue;
  }

  // Now, and not before: xdg-shell kills a client that attaches a buffer to an
  // xdg_surface it has not seen configured ("xdg_surface has never been
  // configured"), and the role has to be set first or agl-compositor drops the
  // surface as roleless. After the first configure is both the earliest legal
  // point and still well ahead of the engine's first frame.
  if (m_type == WINDOW_BG) {
    MapBackgroundEarly();
  }

  DeclareSurfaceMapping();
  if (m_view_id == 0) {
    m_backend->CreateSurface(m_index, m_base_surface, PhysWidth(),
                             PhysHeight());
  } else {
    m_view_live = m_backend->CreateViewSurface(m_view_id, m_base_surface,
                                               PhysWidth(), PhysHeight());
    if (!m_view_live) {
      ihs::log::error(
          "({}) the backend cannot present view {} on a surface of its own; "
          "it is left out",
          m_index, m_view_id);
    }
  }

  // Register *after* initial geometry has settled so the event-thread
  // OnOutputResized path never observes a partially-constructed window.
  m_display->RegisterWindow(this);

  IHS_TRACE("({}) - WaylandWindow()", m_index);
}

WaylandWindow::~WaylandWindow() {
  IHS_TRACE("({}) + ~WaylandWindow()", m_index);

  // Unregister first so an in-flight wl_output.mode callback can't see
  // us mid-destruction; UnregisterWindow's lock pairs with the snapshot
  // copy in Display::NotifyOutputResized.
  if (m_display) {
    m_display->UnregisterWindow(this);
  }

  if (m_base_frame_callback)
    wl_callback_destroy(m_base_frame_callback);

  // An added view's EGL surface and wl_egl_window go before the wl_surface
  // they wrap. The view is out of the engine by now (FlutterView removes it,
  // or the engine is gone).
  if (m_view_id != 0 && m_view_live && m_backend != nullptr) {
    m_backend->DestroyViewSurface(m_view_id);
    m_view_live = false;
  }

  // The role (xdg_surface/toplevel, ivi_surface, ...) is destroyed by
  // m_shell_surface's destructor.
  m_shell_surface.reset();

  m_fractional_scale.reset();
  if (m_viewport != nullptr) {
    wl_proxy_marshal(m_viewport,
                     viewporter::client::wp_viewport_traits::Op::Destroy);
    wl_proxy_destroy(m_viewport);
  }
  wl_surface_destroy(m_base_surface);

  IHS_TRACE("({}) - ~WaylandWindow()", m_index);
}

int32_t WaylandWindow::PhysWidth() const {
  return ivi::ScalePolicy::ScaledDim(m_geometry.width, m_scale_120);
}

int32_t WaylandWindow::PhysHeight() const {
  return ivi::ScalePolicy::ScaledDim(m_geometry.height, m_scale_120);
}

void WaylandWindow::DeclareSurfaceMapping() const {
  // Tell the compositor how the attached buffer maps onto the surface.
  // Viewport: buffer of any size presents at the logical size; buffer scale
  // stays 1 (mixing the two is a protocol footgun). Fallback: integer
  // buffer scale — the only mapping ancient stacks (Westeros) understand.
  if (m_viewport != nullptr) {
    // wp_viewport.set_destination rejects any non-positive dimension with the
    // fatal bad_value protocol error (disconnecting the whole client). A
    // zero-size geometry — e.g. view.width/height configured to 0, or an
    // early call before the first configure — is benign for the fallback
    // buffer-scale path but would be lethal here, so skip the mapping until
    // the geometry is valid; the next configure/resize re-declares it.
    if (m_geometry.width <= 0 || m_geometry.height <= 0) {
      return;
    }
    wl_proxy_marshal(m_viewport,
                     viewporter::client::wp_viewport_traits::Op::SetDestination,
                     m_geometry.width, m_geometry.height);
    // Surface coordinates are the destination we just declared. Backend-wide
    // state, so view 0's window only.
    if (m_backend != nullptr && m_view_id == 0) {
      m_backend->SetSurfaceLogicalSize(m_geometry.width, m_geometry.height);
    }
  } else {
    const int32_t scale =
        std::max(1, static_cast<int32_t>(std::lround(m_scale)));
    wl_surface_set_buffer_scale(m_base_surface, scale);
    // On this path the compositor derives the surface size as buffer / scale,
    // so report that rather than m_geometry -- the two differ when m_scale is
    // fractional, which is exactly why the viewport path is preferred.
    if (m_backend != nullptr && m_view_id == 0) {
      m_backend->SetSurfaceLogicalSize(PhysWidth() / scale,
                                       PhysHeight() / scale);
    }
  }
}

int32_t WaylandWindow::BestOutputScale120() const {
  int32_t best = m_display->GetBufferScale(m_output_index);
  for (const uint32_t idx : m_entered_outputs) {
    best = std::max(best, m_display->GetBufferScale(idx));
  }
  return std::max(1, best) * ivi::ScalePolicy::kUnityScale120;
}

void WaylandWindow::ApplyScale(const int32_t scale_120) {
  if (scale_120 <= 0 || scale_120 == m_scale_120) {
    return;
  }
  m_scale_120 = scale_120;
  m_scale = ivi::ScalePolicy::CanvasScale(scale_120);
  ihs::log::debug(
      "({}) ApplyScale: {} ({}/120) — {}x{} logical -> {}x{} buffer px",
      m_index, m_scale.load(), scale_120, m_geometry.width, m_geometry.height,
      PhysWidth(), PhysHeight());

  DeclareSurfaceMapping();
  if (m_flutter_engine) {
    // An added view's ratio travels with its size, in ResizeTarget.
    ResizeTarget();
    if (m_view_id == 0) {
      m_flutter_engine->SetPixelRatio(PixelRatio());
    }
    m_flutter_engine->SetPointerScale(m_scale, m_view_id);
  }
  if (m_view != nullptr) {
    m_view->UpdateDisplayMetadata();
  }
}

void WaylandWindow::handle_base_surface_enter(void* data,
                                              struct wl_surface* /* surface */,
                                              struct wl_output* output) {
  auto* d = static_cast<WaylandWindow*>(data);

  const size_t idx = d->m_display->GetOutputIndexByHandle(output);
  if (idx < d->m_display->OutputCount()) {
    d->m_entered_outputs.insert(static_cast<uint32_t>(idx));
  }
  if (!d->m_fractional_scale) {
    d->ApplyScale(d->BestOutputScale120());
  }
}

void WaylandWindow::handle_base_surface_leave(void* data,
                                              struct wl_surface* /* surface */,
                                              struct wl_output* output) {
  auto* d = static_cast<WaylandWindow*>(data);

  const size_t idx = d->m_display->GetOutputIndexByHandle(output);
  if (idx < d->m_display->OutputCount()) {
    d->m_entered_outputs.erase(static_cast<uint32_t>(idx));
  }
  // Empty set (left all known outputs): keep the current scale; the next
  // enter corrects it.
  if (!d->m_fractional_scale && !d->m_entered_outputs.empty()) {
    d->ApplyScale(d->BestOutputScale120());
  }
}

void WaylandWindow::OnOutputScaleChanged(const size_t output_index,
                                         const int32_t /* new_scale */) {
  if (m_fractional_scale) {
    return;  // fractional source owns the scale
  }
  const bool relevant =
      output_index == m_output_index ||
      m_entered_outputs.count(static_cast<uint32_t>(output_index)) != 0;
  if (relevant) {
    ApplyScale(BestOutputScale120());
  }
}

const struct wl_surface_listener WaylandWindow::m_base_surface_listener = {
    .enter = handle_base_surface_enter,
    .leave = handle_base_surface_leave,
#if WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION
    .preferred_buffer_scale = nullptr,
#endif
#if WL_SURFACE_PREFERRED_BUFFER_TRANSFORM_SINCE_VERSION
    .preferred_buffer_transform = nullptr,
#endif
};

void WaylandWindow::OnOutputResized(const size_t output_index,
                                    const int32_t new_w,
                                    const int32_t new_h) {
  if (output_index != m_output_index) {
    return;
  }
  // Only shrink — Weston (nested) emits a fresh wl_output.mode whenever
  // the host window is resized but does NOT re-send xdg_toplevel.configure,
  // so without this hook a 1024x768 surface stays oversized after the user
  // pulls Weston down to 1024x640 and Weston starts spamming events to
  // compensate ("Data too big for buffer"). Growth is the compositor's
  // call — leave that to the next configure.
  if (new_w <= 0 || new_h <= 0) {
    return;
  }
  int32_t target_w = m_geometry.width;
  int32_t target_h = m_geometry.height;
  if (target_w > new_w) {
    target_w = new_w;
  }
  if (target_h > new_h) {
    target_h = new_h;
  }
  if (target_w == m_geometry.width && target_h == m_geometry.height) {
    return;
  }
  m_geometry.width = target_w;
  m_geometry.height = target_h;
  DeclareSurfaceMapping();
  ResizeTarget();
}

bool WaylandWindow::ActivateSystemCursor(int32_t device,
                                         const std::string& kind) const {
  return m_display->ActivateSystemCursor(device, kind);
}

void WaylandWindow::SetEngine(const std::shared_ptr<Engine>& engine) {
  m_flutter_engine = engine;
  if (m_flutter_engine && m_view_id != 0) {
    // An added view joins the running engine at its settled size. The engine
    // must be running: AddView is refused before Engine::Run.
    if (!m_view_live) {
      return;
    }
    m_flutter_engine->SetPointerScale(m_scale, m_view_id);
    const auto result = m_flutter_engine->AddView(
        m_view_id, static_cast<size_t>(PhysWidth()),
        static_cast<size_t>(PhysHeight()), PixelRatio(),
        homescreen::DisplayIdForView(m_view_id));
    ihs::log::info(
        "({}) AddView id={} {}x{} pixel_ratio={} display={} result={}", m_index,
        m_view_id, PhysWidth(), PhysHeight(), PixelRatio(),
        homescreen::DisplayIdForView(m_view_id), static_cast<int>(result));
    if (result == kSuccess) {
      m_view_added.store(true, std::memory_order_release);
    } else {
      m_backend->DestroyViewSurface(m_view_id);
      m_view_live = false;
    }
    return;
  }
  if (m_flutter_engine) {
    // Flutter window metrics are physical (buffer) pixels.
    auto result = m_flutter_engine->SetWindowSize(
        static_cast<size_t>(PhysHeight()), static_cast<size_t>(PhysWidth()));
    if (result != kSuccess) {
      ihs::log::error("Failed to set Flutter Engine Window Size");
    }

    result = m_flutter_engine->SetPixelRatio(PixelRatio());
    if (result != kSuccess) {
      ihs::log::error("Failed to set Flutter Engine Pixel Ratio");
    }

    // Input arrives in surface-local units; only the surface scale converts
    // it to buffer px — see Engine::SetPointerScale() for why the config
    // pixel_ratio must not be folded in.
    m_flutter_engine->SetPointerScale(m_scale);
  }
}

WaylandWindow::window_type WaylandWindow::get_window_type(
    const std::string& type) {
  if (type == "NORMAL") {
    return WINDOW_NORMAL;
  }
  if (type == "BG") {
    return WINDOW_BG;
  }
  if (type == "PANEL_TOP") {
    return WINDOW_PANEL_TOP;
  }
  if (type == "PANEL_BOTTOM") {
    return WINDOW_PANEL_BOTTOM;
  }
  if (type == "PANEL_LEFT") {
    return WINDOW_PANEL_LEFT;
  }
  if (type == "PANEL_RIGHT") {
    return WINDOW_PANEL_RIGHT;
  }
  return WINDOW_NORMAL;
}

bool WaylandWindow::RequestSize(
    const std::optional<std::pair<int32_t, int32_t>> size) {
  if (!size.has_value() && !m_size_before_app.has_value()) {
    return true;  // never resized by the app
  }
  const auto [width, height] = size.has_value() ? *size : *m_size_before_app;
  if (width <= 0 || height <= 0) {
    return false;
  }
  if (!Resizable()) {
    ihs::log::info(
        "({}) resize to {}x{} refused: the compositor sizes a {} window",
        m_index, width, height,
        m_fullscreen.load() ? "fullscreen" : "maximized");
    return false;
  }
  if (width == m_geometry.width && height == m_geometry.height) {
    return true;
  }
  ihs::log::info("({}) resize {}x{} -> {}x{} logical px by the app", m_index,
                 m_geometry.width, m_geometry.height, width, height);
  if (size.has_value() && !m_size_before_app.has_value()) {
    m_size_before_app.emplace(m_geometry.width, m_geometry.height);
  } else if (!size.has_value()) {
    m_size_before_app.reset();
  }
  m_window_size.width = width;
  m_window_size.height = height;
  m_geometry.width = width;
  m_geometry.height = height;
  DeclareSurfaceMapping();
  ResizeTarget();
  if (m_view != nullptr) {
    m_view->UpdateDisplayMetadata();
  }
  return true;
}

void WaylandWindow::SetBasePixelRatio(const double ratio) {
  m_pixel_ratio.store(ratio);
  if (!m_flutter_engine) {
    return;
  }
  if (m_view_id == 0) {
    m_flutter_engine->SetPixelRatio(PixelRatio());
    return;
  }
  // An added view's ratio travels with its size.
  if (m_view_live && m_view_added.load(std::memory_order_acquire)) {
    m_flutter_engine->SetViewSize(m_view_id, static_cast<size_t>(PhysWidth()),
                                  static_cast<size_t>(PhysHeight()),
                                  PixelRatio(),
                                  homescreen::DisplayIdForView(m_view_id));
  }
}

void WaylandWindow::ResizeTarget() {
  if (m_view_id == 0) {
    m_backend->Resize(m_index, m_flutter_engine.get(), PhysWidth(),
                      PhysHeight());
    return;
  }
  if (!m_view_live) {
    return;
  }
  m_backend->ResizeView(m_view_id, PhysWidth(), PhysHeight());
  if (m_flutter_engine && m_view_added.load(std::memory_order_acquire)) {
    const auto result = m_flutter_engine->SetViewSize(
        m_view_id, static_cast<size_t>(PhysWidth()),
        static_cast<size_t>(PhysHeight()), PixelRatio(),
        homescreen::DisplayIdForView(m_view_id));
    if (result != kSuccess && result != kInternalInconsistency) {
      ihs::log::error("({}) SetViewSize for view {} failed: {}", m_index,
                      m_view_id, static_cast<int>(result));
    }
  }
}

void WaylandWindow::CloseAddedView() {
  if (!m_view_live) {
    return;
  }
  ihs::log::info("({}) compositor closed the window of view {}; removing it",
                 m_index, m_view_id);
  LeaveEngine();
  // Unmap: no buffer is attached from here on.
  wl_surface_attach(m_base_surface, nullptr, 0, 0);
  wl_surface_commit(m_base_surface);
}

void WaylandWindow::LeaveEngine() {
  if (m_view_id == 0 || !m_view_live) {
    return;
  }
  // Input first: nothing may be routed to the view once it is gone.
  if (m_display) {
    m_display->ForgetSurface(m_base_surface);
  }
  if (m_flutter_engine && m_view_added.exchange(false)) {
    (void)m_flutter_engine->RemoveView(m_view_id);
  }
  m_backend->DestroyViewSurface(m_view_id);
  m_view_live = false;
}

void WaylandWindow::HandleCompositorClose(const size_t index) {
  ihs::log::info("({}) compositor closed the window; shutting down", index);
  RequestShutdown();
}

const wl_buffer_listener WaylandWindow::kPlaceholderListener = {
    WaylandWindow::OnPlaceholderRelease};

void WaylandWindow::OnPlaceholderRelease(void* data, wl_buffer* /* buffer */) {
  static_cast<WaylandWindow*>(data)->ReleasePlaceholder();
}

void WaylandWindow::MapBackgroundEarly() {
  if (m_placeholder_buffer != nullptr) {
    return;
  }
  if (!m_display->HasShm()) {
    return;
  }
  wl_shm* shm = m_display->GetShm();
  const int32_t w = m_geometry.width > 0 ? m_geometry.width : 1;
  const int32_t h = m_geometry.height > 0 ? m_geometry.height : 1;
  const size_t stride = static_cast<size_t>(w) * 4;
  const size_t needed = stride * static_cast<size_t>(h);

  const int fd = memfd_create("ihs-bg-placeholder", MFD_CLOEXEC);
  if (fd < 0) {
    return;
  }
  if (ftruncate(fd, static_cast<off_t>(needed)) < 0) {
    close(fd);
    return;
  }
  void* data = mmap(nullptr, needed, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED) {
    close(fd);
    return;
  }
  // Opaque black. The screen is black at this point anyway, so this shows
  // nothing new; it exists to give the surface a buffer.
  std::memset(data, 0, needed);
  for (size_t i = 3; i < needed; i += 4) {
    static_cast<unsigned char*>(data)[i] = 0xFF;
  }

  wl_shm_pool* pool = wl_shm_create_pool(shm, fd, static_cast<int32_t>(needed));
  close(fd);
  if (pool == nullptr) {
    munmap(data, needed);
    return;
  }
  wl_buffer* buffer = wl_shm_pool_create_buffer(
      pool, 0, w, h, static_cast<int32_t>(stride), WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  if (buffer == nullptr) {
    munmap(data, needed);
    return;
  }

  m_placeholder_buffer = buffer;
  m_placeholder_data = data;
  m_placeholder_size = needed;
  wl_buffer_add_listener(buffer, &kPlaceholderListener, this);

  wl_surface_attach(m_base_surface, buffer, 0, 0);
  wl_surface_damage(m_base_surface, 0, 0, w, h);
  wl_surface_commit(m_base_surface);
  ihs::log::debug(
      "[WaylandWindow] background mapped early with a {}x{} placeholder", w, h);
}

void WaylandWindow::ReleasePlaceholder() {
  if (m_placeholder_buffer != nullptr) {
    wl_buffer_destroy(m_placeholder_buffer);
    m_placeholder_buffer = nullptr;
  }
  if (m_placeholder_data != nullptr) {
    munmap(m_placeholder_data, m_placeholder_size);
    m_placeholder_data = nullptr;
    m_placeholder_size = 0;
  }
}
