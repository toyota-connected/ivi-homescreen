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

#include "flutter_view.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include "engine_switches.h"
#include "libflutter_engine.h"
#include "logging/logging.h"

#include <cassert>
#include <memory>
#include <set>
#include <utility>

#include "asio/post.hpp"

#include "app.h"
#include "backend/backend_registry.h"
#include "backend/register_backends.h"

// Independent guards so several backends can be compiled into one binary
// (Backend::Create selects per view at runtime). Header guards make the
// repeated drm_display.h include harmless.
#if BUILD_BACKEND_DRM_KMS_EGL
#include "backend/drm_kms_egl/drm_backend.h"
#include "backend/drm_kms_egl/drm_cursor.h"  // DrmCursor -> ICursorShapeSink*
#include "backend/drm_kms_egl/gl_cursor.h"   // GlCursor -> ICursorShapeSink*
#include "display/drm_display.h"
#endif
#if BUILD_BACKEND_DRM_KMS_VULKAN
#include "backend/drm_kms_egl/drm_cursor.h"  // DrmCursor -> ICursorShapeSink*
#include "backend/drm_kms_vulkan/vulkan_drm_backend.h"
#include "display/drm_display.h"
#endif
#if BUILD_BACKEND_SOFTWARE
#include "backend/software/sink_factory.h"
#include "backend/software/software_backend.h"
#include "display/software_display.h"
#endif
#if BUILD_BACKEND_HEADLESS_EGL
#include "backend/headless_egl/headless_egl.h"
#endif
#if BUILD_BACKEND_WAYLAND_EGL
#include "backend/wayland_egl/wayland_egl.h"
#endif
#if BUILD_BACKEND_WAYLAND_VULKAN
#include "backend/wayland_vulkan/wayland_vulkan.h"
#endif
#include <key_event_handler.h>
#include <text_input_plugin.h>

#include "configuration/configuration.h"
#include "display/output.h"          // homescreen::BackendFamily
#include "display/output_manager.h"  // homescreen::OutputManager
#include "platform/homescreen/platform_views/platform_view_host.h"
#if BUILD_COMPOSITOR
#include "platform/homescreen/platform_views/platform_view_registry.h"
#endif
#include "engine.h"
#include "logging.h"
#include "main_loop_waker.h"
#include "platform/homescreen/flutter_desktop_messenger.h"
#include "platform/homescreen/texture_span.h"
#ifdef ENABLE_PLUGIN_GSTREAMER_EGL
#include "plugins/gstreamer_egl/gstreamer_egl.h"
#endif
#ifdef ENABLE_PLUGIN_COMP_SURF
#include "compositor_surface.h"
#endif

#if ENABLE_PLUGINS
extern void PluginsApiRegisterPlugins(FlutterDesktopEngineRef engine);
#endif

#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
#include "wayland/display.h"
#include "wayland/window.h"
#endif

extern void SetUpCommonEngineState(FlutterDesktopEngineState* state,
                                   FlutterView* view);

#if BUILD_HUD
#include "backend/hud/ihud.h"

namespace {
// Translate the view's [hud] config into an ihs::hud::HudConfig, returning
// whether config asked for the HUD (OR-ed with IVI_HUD in the backend).
bool BuildHudConfig(const Configuration::Config& config,
                    ihs::hud::HudConfig& out) {
  const auto& h = config.hud;
  if (h.corner) {
    const std::string& c = *h.corner;
    if (c == "top-right") {
      out.corner = ihs::hud::HudConfig::Corner::kTopRight;
    } else if (c == "bottom-left") {
      out.corner = ihs::hud::HudConfig::Corner::kBottomLeft;
    } else if (c == "bottom-right") {
      out.corner = ihs::hud::HudConfig::Corner::kBottomRight;
    } else {
      out.corner = ihs::hud::HudConfig::Corner::kTopLeft;
    }
  }
  if (h.margin) {
    out.margin = static_cast<float>(*h.margin);
  }
  if (h.font_scale) {
    out.font_scale = static_cast<float>(*h.font_scale);
  }
  if (h.bg_alpha) {
    out.bg_alpha = static_cast<float>(*h.bg_alpha);
  }
  // "#RRGGBB" or "#RRGGBBAA" -> normalized floats.
  if (h.text_color && !h.text_color->empty()) {
    std::string s = *h.text_color;
    if (s.front() == '#') {
      s.erase(0, 1);
    }
    auto hex = [&](size_t i) -> float {
      const auto b =
          static_cast<unsigned>(std::stoul(s.substr(i, 2), nullptr, 16));
      return static_cast<float>(b) / 255.0f;
    };
    try {
      if (s.size() >= 6) {
        out.text_r = hex(0);
        out.text_g = hex(2);
        out.text_b = hex(4);
        out.text_a = s.size() >= 8 ? hex(6) : 1.0f;
      }
    } catch (const std::exception&) {
      // Malformed color: keep the default (opaque white).
    }
  }
  return h.enable.value_or(false);
}
}  // namespace
#endif  // BUILD_HUD

// The single per-view Backend factory (declared in backend/backend.h).
// Delegates to the runtime BackendRegistry: the resolved descriptor's
// make_backend holds the concrete-backend construction + post-creation wiring
// that used to live here as an #if/#elif chain (now in
// backend/register_backends.cc). The backend is resolved per view from its own
// config (ResolveKeyForConfig), so each view runs the renderer its bundle asked
// for -- matching the device-context display App placed it on.
std::shared_ptr<Backend> Backend::Create(
    const Configuration::Config& config,
    const std::shared_ptr<IDisplay>& display) {
  auto& registry = backend::BackendRegistry::Instance();
  const std::string key = ResolveKeyForConfig(registry, config);
  const backend::BackendDescriptor* descriptor = registry.Resolve(key);
  if (descriptor == nullptr) {
    ihs::log::critical("[FlutterView] no backend resolved for view (key='{}')",
                       key);
    return nullptr;
  }
#if BUILD_COMPOSITOR
  const bool drm_egl = descriptor->key == "drm-kms-egl" ||
                       descriptor->key == "wayland-leased-drm-egl" ||
                       descriptor->key == "drm-lease-manager-egl";
#else
  // DRM EGL multisamples the compositor's backing stores; without the
  // compositor it has none.
  const bool drm_egl = false;
#endif
  if (config.msaa_samples.has_value() && descriptor->key != "wayland-egl" &&
      !drm_egl) {
    // Only Wayland EGL, and DRM EGL with the compositor, read it. Said here
    // rather than in each factory, which would each have to remember to.
    ihs::log::warn("msaa_samples = {} is ignored by the {} backend",
                   *config.msaa_samples, descriptor->key);
  }
  auto backend = descriptor->make_backend(config, display.get());
#if BUILD_HUD
  if (backend) {
    ihs::hud::HudConfig hc;
    const bool enable = BuildHudConfig(config, hc);
    backend->SetHudConfig(hc, enable);
  }
#endif
  return backend;
}

FlutterView::FlutterView(Configuration::Config config,
                         const size_t index,
                         std::string name,
                         const std::shared_ptr<IDisplay>& display)
    : m_display(display),
      m_config(std::move(config)),
      m_index(index),
      m_name(std::move(name)),
      m_platform_view_scene([this](const int64_t id, const bool suspended) {
        // Raster thread; the registry wants the platform thread.
        PostToPlatformThread([this, id] {
          // The state now, not the one this change made: a later change may
          // already have undone it.
          TellPlatformViewSuspended(
              static_cast<int32_t>(id),
              m_platform_view_scene.Suspended(id) || m_suspended,
              /*if_changed=*/true);
        });
        ihs::log::debug("[FlutterView] view {}: platform view {} {} the scene",
                        m_index, id, suspended ? "left" : "re-entered");
      }) {
  // Record the renderer before the backend is built: a backend's constructor
  // decides things that depend on it -- drm_kms_vulkan declares the instance
  // extensions Impeller's capability check reads -- and that runs well before
  // Initialize() assembles the final switch list. The configured switches are
  // authoritative here; Initialize() records again afterwards, because it can
  // add one of its own.
  ihs::engine_switches::SetImpellerActive(
      EngineSwitchesEnableImpeller(m_config.view.engine_args));
  // And have the engine library at hand: under Impeller a Vulkan backend
  // looks at it to settle how it presents (backend/vulkan/impeller_stores.h),
  // and drm-kms-vulkan does that while it is built, for its added outputs.
  // The engine itself is loaded later, by Engine, as before.
  if (ihs::engine_switches::ImpellerActive() &&
      !m_config.view.bundle_path.empty()) {
    LibFlutterEngine::Peek(
        LibFlutterEngine::PathFor(m_config.view.bundle_path).c_str());
  }
  m_backend = Backend::Create(m_config, display);
  ResolveAutoPixelRatio();

  IHS_DEBUG("Width: {}, Height: {}",
            m_config.view.width.value_or(kDefaultViewWidth),
            m_config.view.height.value_or(kDefaultViewHeight));

#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  // Construct the WaylandWindow only when the active backend drives a Wayland
  // Display. In a multi-backend binary the DRM/software backends are compiled
  // in too; their IDisplay is not a wayland Display, so the cast is null and we
  // skip (those backends render without a WaylandWindow).
  if (auto* wl = dynamic_cast<Display*>(display.get())) {
    // Pin the view to a physical output when [view.output] names one:
    // OutputManager applies the view's OutputMatch through the Display's
    // IOutputProvider (the same resolver the DRM path uses for connectors),
    // and the matched output's handle maps back to the index a WaylandWindow
    // targets.  By handle, not by name: a compositor whose wl_output is older
    // than v4, or a client built against libwayland older than 1.20, sees no
    // names, and the first output would match whatever was asked (#974).
    // Fall back to the explicit wl_output_index when no [view.output]
    // constraint is set or nothing live satisfies it -- preserving
    // single-output behavior.
    uint32_t wl_output_index = m_config.view.wl_output_index.value_or(0);
    const auto resolved = homescreen::OutputManager::ResolveForViewDetailed(
        m_config, display.get(), homescreen::BackendFamily::kWayland);
    if (resolved.bound()) {
      if (const auto idx = wl->WlOutputIndexForHandle(resolved.handle)) {
        wl_output_index = *idx;
        ihs::log::info("[FlutterView] view {} bound to wl_output {} ('{}')",
                       m_index, wl_output_index, resolved.name);
      } else {
        ihs::log::warn(
            "[FlutterView] resolved wl_output '{}' is not live; using "
            "wl_output_index {}",
            resolved.name, wl_output_index);
      }
    } else if (resolved.status ==
               homescreen::OutputResolution::Status::kUnresolved) {
      const auto& match = m_config.view.output;
      ihs::log::warn(
          "[FlutterView] no connected output satisfies view {}'s match "
          "(output_id='{}' wl_name='{}' index={}); using wl_output_index {}",
          m_index, match.output_id.value_or("-"), match.wl_name.value_or("-"),
          match.index ? std::to_string(*match.index) : "-", wl_output_index);
    }
    // Record the output the view actually landed on, by index rather than by
    // what the config asked for. Those differ in two ordinary cases: no
    // [view.output] at all, and a named output that is not live -- in both the
    // view still sits on some real output, and a listener that cannot name it
    // cannot tell that a mode change underneath it matters.
    m_wayland_bound_output = wl->WlOutputRefForIndex(wl_output_index);

    m_wayland_window = std::make_shared<WaylandWindow>(
        m_index, std::dynamic_pointer_cast<Display>(display),
        m_config.view.window_type, wl->GetWlOutput(wl_output_index),
        wl_output_index, m_config.app_id,
        m_config.view.fullscreen.value_or(false),
        m_config.view.width.value_or(kDefaultViewWidth),
        m_config.view.height.value_or(kDefaultViewHeight), PixelRatio(),
        m_config.view.activation_area_x, m_config.view.activation_area_y,
        m_config.view.activation_area_width,
        m_config.view.activation_area_height, m_backend.get(),
        m_config.view.ivi_surface_id.value_or(0), this);
    InitAddedViews();
  }
#endif

  m_state = std::make_unique<FlutterDesktopViewControllerState>();
  m_state->view = this;
  m_state->view_wrapper = std::make_unique<FlutterDesktopView>();
  m_state->view_wrapper->view = this;

  // Create engine_state locally so we own it through configuration; it'll
  // be moved into m_flutter_engine in Initialize() so that it survives
  // FlutterEngineDeinitialize. m_state holds a non-owning raw pointer.
  m_pending_engine_state = std::make_unique<FlutterDesktopEngineState>();
  m_state->engine_state = m_pending_engine_state.get();
  m_state->engine_state->view_controller = m_state.get();

  // Set the flutter assets folder
  std::filesystem::path path = m_config.view.bundle_path;
  path /= kBundleFlutterAssets;
  m_state->engine_state->flutter_asset_directory = path.generic_string();

  SetUpCommonEngineState(m_state->engine_state, this);

  // Set up the keyboard handlers
  auto internal_plugin_messenger =
      m_state->engine_state->internal_plugin_registrar->messenger();
  // TextInputPlugin is owned by the controller state so that KeyEventHandler
  // can hold a raw pointer to it for fallback text insertion.
  m_state->text_input_plugin =
      std::make_unique<flutter::TextInputPlugin>(internal_plugin_messenger);

#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  // Wire the compositor IME (zwp_text_input_v3) seam: the plugin drives the
  // Wayland Display's text-input on show/hide/cursor-rect, and Display posts
  // the IME's commit/preedit edits back onto the engine strand. A no-op when
  // the compositor never advertised the text-input manager.
  if (auto* wl_display = dynamic_cast<Display*>(m_display.get())) {
    auto* plugin = m_state->text_input_plugin.get();
    // The field's rectangle is in its view's coordinates; Display holds it
    // back while another view's surface has keyboard focus. The engine,
    // made later in Initialize, is only compared, never called.
    auto* state = m_state.get();
    plugin->SetImeActivate([wl_display, plugin, state](
                               uint32_t hint, uint32_t purpose, int32_t x,
                               int32_t y, int32_t w, int32_t h) {
      wl_display->ActivateTextInput(hint, purpose, x, y, w, h, state->engine,
                                    plugin->client_view_id());
    });
    plugin->SetImeDeactivate(
        [wl_display]() { wl_display->DeactivateTextInput(); });
    plugin->SetImeUpdateCursorRect(
        [wl_display, plugin, state](int32_t x, int32_t y, int32_t w,
                                    int32_t h) {
          wl_display->UpdateTextInputCursorRect(x, y, w, h, state->engine,
                                                plugin->client_view_id());
        });
    plugin->SetImeUpdateSurrounding([wl_display](const std::string& utf8,
                                                 uint32_t cursor,
                                                 uint32_t anchor) {
      wl_display->UpdateTextInputSurrounding(utf8, cursor, anchor);
    });
  }
#endif

  // Create KeyEventHandler and register it.
  auto keh_owned =
      std::make_unique<flutter::KeyEventHandler>(internal_plugin_messenger);
  m_key_event_handler = keh_owned.get();
  m_state->keyboard_hook_handlers.push_back(std::move(keh_owned));

  m_display->SetViewControllerState(m_state->engine_state->view_controller);

#if ENABLE_PLUGINS
  PluginsApiRegisterPlugins(m_state->engine_state);
#endif

  // The backend has picked its output by now, so this is the placement the
  // view will actually run on rather than the one it asked for.
  if (const auto bound = BoundOutput()) {
    ihs::log::debug("[FlutterView] view {} is on output '{}'", m_index, *bound);
  } else {
    ihs::log::debug("[FlutterView] view {} has no output binding to track",
                    m_index);
  }
}

FlutterView::~FlutterView() {
  // Latch shutting_down on the texture registrar BEFORE m_state destructs.
  // Plugin streaming threads (video_player's gstreamer handoff is the
  // canonical case) call FlutterDesktopTexture{Make,Clear}Current and
  // MarkExternalTextureFrameAvailable from their own threads, independent
  // of the Flutter engine's lifecycle. Once m_state.reset() runs, the
  // texture_registrar inside m_state->engine_state is freed and the
  // engine/view_controller back-pointers dangle. Setting the gate here
  // makes those entry points return false instead of dereferencing freed
  // memory while the plugin's pipeline winds down.
  //
  // A plugin thread may be between TextureMakeCurrent and TextureClearCurrent
  // right now, with its context current.  Wait for it to clear before the
  // backend destroys EGL below; otherwise the driver later waits on fences
  // against a closed fd.  The wait is bounded so a stuck plugin cannot hang
  // shutdown.
  if (m_state && m_state->engine_state &&
      m_state->engine_state->texture_registrar) {
    if (!BeginTextureShutdown(m_state->engine_state->texture_registrar.get(),
                              std::chrono::milliseconds(500))) {
      ihs::log::warn(
          "[FlutterView] a plugin texture context was still current after "
          "500 ms; tearing down anyway");
    }
  }

  // Null the messenger's engine pointer for the same reason — the
  // singleton plugin_common_glib::MainLoop outlives main() and its glib
  // thread can dispatch a queued gst bus message into a freed
  // VideoPlayer, which calls FlutterDesktopMessengerSend on a messenger
  // whose engine_state has been freed. SetEngine takes the messenger's
  // own mutex; FlutterDesktopMessengerSendWithReply takes the same
  // mutex and bails when engine is null.
  if (m_state && m_state->engine_state && m_state->engine_state->messenger) {
    m_state->engine_state->messenger->SetEngine(nullptr);
  }

  // Ordered shutdown. The three steps below must run in this order; relying
  // on member-destruction order instead races the engine's rasterizer thread
  // against GL/WSI teardown (SIGSEGV) or strands GPU resources behind a
  // freed wl_surface.
  //
  // 1. Stop the backend's vsync/event-loop monitor while the engine and its
  //    platform task runner are still alive. DRM's monitor is an asio
  //    async_wait on the drm fd living on that runner; if it's still
  //    outstanding when the runner is destroyed, TaskRunner::~TaskRunner
  //    blocks forever joining a worker parked in epoll_wait. This does NOT
  //    touch GL/WSI resources. No-op for backends without a monitor.
  if (m_backend) {
    m_backend->StopVsyncMonitor();
  }

  // 2. Point of control: stop the engine and join the platform, UI and
  //    rasterizer threads. Until this returns the rasterizer can still call
  //    into the backend (VsyncTrampoline / PresentLayers) and hold a GL
  //    context current. Doing this explicitly here — rather than leaving it
  //    to m_flutter_engine's destruction further down — guarantees no engine
  //    thread is alive for step 3.
  if (m_flutter_engine) {
    m_flutter_engine->Shutdown();
  }
  // Plugins are destroyed here: the engine has released every external
  // texture frame, and the backend's contexts and device are still alive, so
  // a plugin's destructor can free the textures and GPU objects it owns.
  // Before this, nothing destroyed plugins at all; their GPU objects outlived
  // the device.  Platform-view host calls still work from these destructors;
  // the host is uninstalled just below.
  if (m_state != nullptr) {
    DestroyPluginsAfterEngineShutdown(m_state->engine_state);
  }
  // Plugin threads (a game engine's, say) can outlive the Flutter engine and
  // keep calling ihs_pv_*; once the engine state below is freed those calls
  // would reach into it. Platform views were disposed in the shutdown above.
  // Installed with or without the compositor, so uninstalled either way.
  if (m_state != nullptr) {
    UninstallPlatformViewHost(m_state->engine_state);
  }
#if BUILD_COMPOSITOR
  // Imports kept for reuse belong to the backend's device, which outlives
  // this body; free them while it is alive. No frame binds them.
  ReleasePlatformViewImports();
#endif

  // 3. Now that no engine thread is alive, release the backend's GL contexts
  //    and render surfaces, while m_wayland_window (wl_surface) and m_display
  //    (wl_display) are still alive — both are destroyed later, in member
  //    order — so the EGL surface / EGLDisplay are still valid. No-op for
  //    backends that don't hold such resources.
  if (m_backend) {
    m_backend->ReleaseRenderSurfaces();
  }
}

#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
void FlutterView::InitAddedViews() {
  // [[view.output]] entries 2..N: view 1..N of this one engine, each with a
  // window on its own output (#963). The windows are made here, before the
  // engine runs, since an xdg window waits for its first configure; the
  // views join the engine in Initialize. An entry whose output is absent
  // gets its window when the output appears (SyncAddedViews).
  const uint32_t base_id = m_config.view.ivi_surface_id.value_or(0);
  std::set<uint32_t> surface_ids;
  if (base_id != 0) {
    surface_ids.insert(base_id);
  }
  int64_t view_id = 0;
  for (const auto& entry : m_config.view.additional_outputs) {
    AddedView view;
    view.view_id = ++view_id;
    view.surface_id = homescreen::SurfaceIdForView(entry, base_id, view_id);
    if (view.surface_id != 0 && !surface_ids.insert(view.surface_id).second) {
      ihs::log::error(
          "[FlutterView] view {}: ivi surface id {} is already taken; set a "
          "surface_id on its [[view.output]] entry. It is left out",
          view_id, view.surface_id);
      view.usable = false;
    }
    m_added_views.push_back(std::move(view));
  }
  SyncAddedViews();
  for (const auto& view : m_added_views) {
    if (view.usable && !view.window) {
      ihs::log::warn(
          "[FlutterView] [[view.output]] entry {} matches no live wl_output; "
          "view {} waits for it",
          view.view_id + 1, view.view_id);
    }
  }
}

bool FlutterView::CreateAddedWindow(Display& wl,
                                    AddedView& view,
                                    const uint64_t output) {
  const auto output_index = wl.WlOutputIndexForHandle(output);
  if (!output_index.has_value()) {
    return false;
  }
  auto window = std::make_shared<WaylandWindow>(
      m_index, std::dynamic_pointer_cast<Display>(m_display),
      m_config.view.window_type, wl.GetWlOutput(*output_index), *output_index,
      m_config.app_id, m_config.view.fullscreen.value_or(false),
      m_config.view.width.value_or(kDefaultViewWidth),
      m_config.view.height.value_or(kDefaultViewHeight),
      AppPixelRatio(view.view_id).value_or(ConfiguredPixelRatio()),
      m_config.view.activation_area_x, m_config.view.activation_area_y,
      m_config.view.activation_area_width, m_config.view.activation_area_height,
      m_backend.get(), view.surface_id, this, view.view_id);
  if (!window->ViewLive()) {
    return false;  // the window said why
  }
  ihs::log::info(
      "[FlutterView] view {}: window on wl_output {} ({}), ivi surface {}",
      view.view_id, *output_index,
      wl.WlOutputNameForIndex(*output_index).value_or("?"), view.surface_id);
  view.window = std::move(window);
  view.output = output;
  return true;
}

void FlutterView::JoinAddedView(Display& wl, const AddedView& view) const {
  // SetEngine adds the view at the window's size; only then does the
  // surface route input to it.
  view.window->SetEngine(m_flutter_engine);
  if (view.window->ViewLive()) {
    wl.SetEngine(view.window->GetBaseSurface(), m_flutter_engine.get(),
                 view.view_id);
  }
}

void FlutterView::DropAddedView(AddedView& view) {
  if (view.window) {
    view.window->LeaveEngine();
    view.window.reset();
  }
  view.output = 0;
}
#endif

namespace {
// An output's density from the size its backend reports.
std::optional<double> DensityOf(const Backend::PhysicalOutputSize& size) {
  return homescreen::OutputDensityDpi(size.width_px, size.height_px,
                                      size.width_mm, size.height_mm);
}
}  // namespace

double FlutterView::OutputPixelRatio(
    const int64_t view_id,
    const std::optional<double> density_dpi) const {
  if (const auto app = AppPixelRatio(view_id)) {
    return *app;
  }
  return homescreen::PixelRatioForOutput(m_config.view.pixel_ratio,
                                         m_config.view.reference_dpi,
                                         density_dpi, kDefaultPixelRatio);
}

std::string FlutterView::PixelRatioSource(
    const int64_t view_id,
    const std::optional<double> density_dpi) const {
  if (AppPixelRatio(view_id).has_value()) {
    return "app";
  }
  if (m_config.view.pixel_ratio.has_value()) {
    return "pixel_ratio";
  }
  if (m_config.view.reference_dpi.has_value() && density_dpi.has_value()) {
    return "reference_dpi";
  }
  return "default";
}

std::vector<OutputReport> FlutterView::OutputReports() const {
  const std::lock_guard<std::mutex> lock(m_output_reports_mu);
  return m_output_reports;
}

namespace {
OutputReport ReportFor(const FlutterEngineDisplay& display,
                       const int64_t view_id,
                       std::string output,
                       const double base_pixel_ratio) {
  OutputReport r;
  r.view_id = view_id;
  r.output = std::move(output);
  r.width_px = display.width;
  r.height_px = display.height;
  r.refresh_hz = display.refresh_rate;
  r.pixel_ratio = display.device_pixel_ratio;
  r.output_scale = base_pixel_ratio > 0.0
                       ? display.device_pixel_ratio / base_pixel_ratio
                       : 1.0;
  return r;
}
}  // namespace

void FlutterView::NotifyDisplays(FlutterEngineDisplay primary) const {
  std::vector<FlutterEngineDisplay> displays;
  std::vector<OutputReport> reports;
  [[maybe_unused]] std::string configured_source;
  displays.push_back(primary);
  {
    // View 0. Only the DRM backends know the physical size; the Wayland
    // window's output is known by name alone.
    const auto size = m_backend ? m_backend->PhysicalSize() : std::nullopt;
    OutputReport r =
        ReportFor(primary, 0, BoundOutput().value_or(""), PixelRatio());
    if (size.has_value()) {
      r.width_mm = size->width_mm;
      r.height_mm = size->height_mm;
      r.density_dpi = homescreen::OutputDensityDpi(
          size->width_px, size->height_px, size->width_mm, size->height_mm);
    }
    // The resolved ratio, not the density: ResolveAutoPixelRatio can refuse
    // a density this reports.
    const std::optional<double> resolved_density =
        m_auto_pixel_ratio.has_value() ? r.density_dpi.value_or(0.0)
                                       : std::optional<double>();
    r.pixel_ratio_source = PixelRatioSource(0, resolved_density);
    // What an added Wayland view, on view 0's ratio unless the app set its
    // own, reports.
    configured_source = PixelRatioSource(-1, resolved_density);
    reports.push_back(std::move(r));
  }
  if (m_backend) {
    for (const auto& v : m_backend->AdditionalViews()) {
      const std::optional<double> density = DensityOf(v.physical);
      const double ratio = OutputPixelRatio(v.view_id, density);
      displays.push_back(homescreen::MakeDisplayMetadata(
          v.refresh_hz, v.refresh_hz,
          homescreen::ViewExtent{static_cast<int32_t>(v.width),
                                 static_cast<int32_t>(v.height), 1.0},
          ratio, homescreen::DisplayIdForView(v.view_id), false));
      OutputReport r =
          ReportFor(displays.back(), v.view_id, v.output_name, ratio);
      r.width_mm = v.physical.width_mm;
      r.height_mm = v.physical.height_mm;
      r.density_dpi = density;
      r.pixel_ratio_source = PixelRatioSource(v.view_id, density);
      reports.push_back(std::move(r));
    }
  }
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  // An added view's window is on an output of its own (#963).
  for (const auto& view : m_added_views) {
    const auto& window = view.window;
    if (!window || !window->ViewLive()) {
      continue;
    }
    const auto [width, height] = window->GetSize();
    displays.push_back(homescreen::MakeDisplayMetadata(
        0.0, m_display->GetRefreshRate(window->GetOutputIndex()),
        homescreen::ViewExtent{width, height, window->GetScale()},
        window->BasePixelRatio(),
        homescreen::DisplayIdForView(window->ViewId()), false));
    OutputReport r = ReportFor(displays.back(), window->ViewId(), "",
                               window->BasePixelRatio());
    r.pixel_ratio_source =
        AppPixelRatio(window->ViewId()).has_value() ? "app" : configured_source;
    reports.push_back(std::move(r));
  }
#endif
  // The engine refuses single_display alongside other displays.
  displays.front().single_display = displays.size() == 1;
  // kFlutterEngineDisplaysUpdateTypeStartup is the only value the embedder
  // enum defines (embedder.h): the type names which displays are being
  // described, not whether this is the first time they are. Each call
  // replaces the engine's whole set, so every display goes in every call: a
  // view whose display dropped out would throw the first time it asked for
  // it. On the platform thread, which the engine expects (#959).
  m_flutter_engine->GetPlatformTaskRunner()->RunSync([&]() {
    const auto result = LibFlutterEngine->NotifyDisplayUpdate(
        m_flutter_engine->GetFlutterEngine(),
        kFlutterEngineDisplaysUpdateTypeStartup, displays.data(),
        displays.size());
    // What the app can ask for is what the engine was just told (#953).
    bool changed;
    {
      const std::lock_guard<std::mutex> lock(m_output_reports_mu);
      changed = reports != m_output_reports;
      if (changed) {
        m_output_reports = reports;
      }
    }
    if (changed && m_state && m_state->engine_state != nullptr &&
        m_state->engine_state->ihs_platform_handler) {
      m_state->engine_state->ihs_platform_handler->OutputsChanged(reports);
    }
    return result;
  });
}

double FlutterView::PixelRatio() const {
  if (const auto app = AppPixelRatio(0)) {
    return *app;
  }
  return ConfiguredPixelRatio();
}

std::optional<double> FlutterView::AppPixelRatio(const int64_t view_id) const {
  const std::lock_guard<std::mutex> lock(m_app_pixel_ratio_mu);
  const auto it = m_app_pixel_ratio.find(view_id);
  if (it == m_app_pixel_ratio.end()) {
    return std::nullopt;
  }
  return it->second;
}

FlutterView::SetRatioResult FlutterView::SetAppPixelRatio(
    const int64_t view_id,
    const std::optional<double> ratio) {
  if (!m_flutter_engine || !m_flutter_engine->IsRunning()) {
    return SetRatioResult::kNotRunning;
  }
  // The view has to exist before its ratio can be kept.
  bool known = view_id == 0;
  std::optional<Backend::ViewOutputSpec> drm_view;
  if (m_backend && view_id != 0) {
    for (const auto& v : m_backend->AdditionalViews()) {
      if (v.view_id == view_id) {
        drm_view = v;
        known = true;
      }
    }
  }
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  std::shared_ptr<WaylandWindow> window =
      view_id == 0 ? m_wayland_window : nullptr;
  for (const auto& view : m_added_views) {
    if (view_id != 0 && view.view_id == view_id && view.window &&
        view.window->ViewLive()) {
      window = view.window;
      known = true;
    }
  }
#endif
  if (!known) {
    return SetRatioResult::kUnknownView;
  }
  {
    const std::lock_guard<std::mutex> lock(m_app_pixel_ratio_mu);
    if (ratio.has_value()) {
      m_app_pixel_ratio[view_id] = *ratio;
    } else {
      m_app_pixel_ratio.erase(view_id);
    }
  }
  ihs::log::info("[FlutterView] view {} pixel ratio {} by the app", view_id,
                 ratio.has_value() ? fmt::format("{:.2f}", *ratio)
                                   : std::string("handed back to the config"));
  // The window metrics first, which Flutter lays out with; then the display
  // metadata, which also tells the app (outputChanged).
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  if (window) {
    // A Wayland window multiplies in its output's scale itself.
    window->SetBasePixelRatio(
        view_id == 0 ? PixelRatio() : ratio.value_or(ConfiguredPixelRatio()));
    UpdateDisplayMetadata();
    return SetRatioResult::kDone;
  }
#endif
#if BUILD_BACKEND_DRM_KMS_EGL
  if (drm_view.has_value()) {
    m_flutter_engine->SetViewSize(
        view_id, drm_view->width, drm_view->height,
        OutputPixelRatio(view_id, DensityOf(drm_view->physical)),
        homescreen::DisplayIdForView(view_id));
    UpdateDisplayMetadata();
    return SetRatioResult::kDone;
  }
#endif
  if (view_id != 0) {
    return SetRatioResult::kNotSupported;
  }
  m_flutter_engine->SetPixelRatio(PixelRatio());
  UpdateDisplayMetadata();
  return SetRatioResult::kDone;
}

FlutterView::ResizeResult FlutterView::ResizeView(
    const int64_t view_id,
    const std::optional<uint32_t> width,
    const std::optional<uint32_t> height) {
  if (!m_flutter_engine || !m_flutter_engine->IsRunning()) {
    return ResizeResult::kNotRunning;
  }
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  std::shared_ptr<WaylandWindow> window =
      view_id == 0 ? m_wayland_window : nullptr;
  for (const auto& view : m_added_views) {
    if (view_id != 0 && view.view_id == view_id && view.window &&
        view.window->ViewLive()) {
      window = view.window;
    }
  }
  if (window) {
    if (!window->Resizable()) {
      return ResizeResult::kNotSupported;
    }
    auto* wl = dynamic_cast<Display*>(m_display.get());
    if (wl == nullptr) {
      return ResizeResult::kNotSupported;
    }
    // The window works in surface-local px; the scale turns them into the
    // buffer px asked for.
    const double scale = window->GetScale() > 0.0 ? window->GetScale() : 1.0;
    const auto logical = [scale](const uint32_t px) {
      return std::max<int32_t>(1,
                               static_cast<int32_t>(std::lround(px / scale)));
    };
    std::optional<std::pair<int32_t, int32_t>> size;
    if (width.has_value() && height.has_value()) {
      size.emplace(logical(*width), logical(*height));
    }
    const std::weak_ptr<WaylandWindow> weak = window;
    if (!wl->PostToEventLoop([weak, size]() {
          if (const auto win = weak.lock()) {
            (void)win->RequestSize(size);
          }
        })) {
      return ResizeResult::kNotSupported;
    }
    return ResizeResult::kRequested;
  }
#endif
  if (m_backend && view_id != 0) {
    for (const auto& v : m_backend->AdditionalViews()) {
      if (v.view_id == view_id) {
        return ResizeResult::kNotSupported;
      }
    }
    return ResizeResult::kUnknownView;
  }
#if BUILD_BACKEND_DRM_KMS_EGL
  if (auto* drm = dynamic_cast<DrmBackend*>(m_backend.get())) {
    return drm->RequestRenderSize(width, height) ? ResizeResult::kRequested
                                                 : ResizeResult::kNotSupported;
  }
#endif
  return view_id == 0 ? ResizeResult::kNotSupported
                      : ResizeResult::kUnknownView;
}

double FlutterView::ConfiguredPixelRatio() const {
  if (m_config.view.pixel_ratio.has_value()) {
    return *m_config.view.pixel_ratio;
  }
  return m_auto_pixel_ratio.value_or(kDefaultPixelRatio);
}

void FlutterView::ResolveAutoPixelRatio() {
  if (!m_config.view.reference_dpi.has_value()) {
    return;
  }
  const double reference = *m_config.view.reference_dpi;
  if (m_config.view.pixel_ratio.has_value()) {
    ihs::log::info(
        "[FlutterView] pixel_ratio {} is set; reference_dpi {} not used",
        *m_config.view.pixel_ratio, reference);
    return;
  }
  // Re-resolving after a reconfigure: a panel without a usable size must not
  // keep the ratio of the one before it.
  m_auto_pixel_ratio.reset();
  if (!(reference > 0)) {
    ihs::log::warn("[FlutterView] reference_dpi {} is not positive; ignored",
                   reference);
    return;
  }
  const auto size = m_backend ? m_backend->PhysicalSize() : std::nullopt;
  if (!size.has_value()) {
    ihs::log::warn(
        "[FlutterView] reference_dpi {}: this backend does not report the "
        "output's physical size; pixel ratio {}",
        reference, kDefaultPixelRatio);
    return;
  }
  switch (homescreen::JudgePhysicalSize(size->width_px, size->height_px,
                                        size->width_mm, size->height_mm)) {
    case homescreen::PhysicalSizeVerdict::kUsable:
      break;
    case homescreen::PhysicalSizeVerdict::kNoSize:
      ihs::log::warn(
          "[FlutterView] reference_dpi {}: the output reports no physical "
          "size ({}x{} mm); pixel ratio {}",
          reference, size->width_mm, size->height_mm, kDefaultPixelRatio);
      return;
    case homescreen::PhysicalSizeVerdict::kAspectRatio:
      ihs::log::warn(
          "[FlutterView] reference_dpi {}: the output reports an aspect "
          "ratio, not a size ({}x{} mm); pixel ratio {}",
          reference, size->width_mm, size->height_mm, kDefaultPixelRatio);
      return;
    case homescreen::PhysicalSizeVerdict::kTooDense:
      ihs::log::warn(
          "[FlutterView] reference_dpi {}: {}x{} px on {}x{} mm is {:.0f} "
          "dpi, above the {:.0f} dpi taken as plausible; pixel ratio {}",
          reference, size->width_px, size->height_px, size->width_mm,
          size->height_mm,
          homescreen::DiagonalDensityDpi(size->width_px, size->height_px,
                                         size->width_mm, size->height_mm)
              .value_or(0.0),
          homescreen::kMaxPlausibleDensityDpi, kDefaultPixelRatio);
      return;
  }
  const std::optional<double> dpi = homescreen::OutputDensityDpi(
      size->width_px, size->height_px, size->width_mm, size->height_mm);
  const std::optional<double> ratio =
      homescreen::PixelRatioFromDensity(dpi, reference);
  if (!ratio.has_value()) {
    return;
  }
  m_auto_pixel_ratio = ratio;
  ihs::log::info(
      "[FlutterView] pixel ratio {:.2f}: output {}x{} px, {}x{} mm "
      "({:.1f} dpi), reference {} dpi",
      *ratio, size->width_px, size->height_px, size->width_mm, size->height_mm,
      *dpi, reference);
}

#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
Display* FlutterView::GetDisplay() const {
  return dynamic_cast<Display*>(m_display.get());
}
#endif

std::optional<std::string> FlutterView::BoundOutput() const {
  if (auto ref = BoundOutputRef()) {
    return std::move(ref->name);
  }
  return std::nullopt;
}

std::optional<homescreen::OutputRef> FlutterView::BoundOutputRef() const {
  if (m_output_lost) {
    return std::nullopt;
  }
  // Ask the backend first: it is the only party that knows which output was
  // actually programmed, including the connector it picked on its own when no
  // [view.output] constraint applied. Only the Wayland backends have nothing
  // to say here, and for those the view recorded its own placement.
  if (m_backend) {
    if (auto name = m_backend->BoundOutputName()) {
      return homescreen::OutputRef{std::move(*name), 0};
    }
  }
  return m_wayland_bound_output;
}

namespace {

// Tell every platform view on `view` it has left (or re-entered) the scene.
// Runs on the platform thread; the registry requires it.
void NotifySuspended(FlutterView* view, const bool suspended) {
#if BUILD_COMPOSITOR
  auto* registry = view->GetPlatformViewRegistry();
  if (registry == nullptr) {
    return;
  }
  const auto ids = registry->InstanceIds();
  size_t notified = 0;
  for (const int32_t id : ids) {
    // Unparking leaves a view that is out of the scene suspended.
    const bool off = suspended || view->PlatformViewSceneSuspended(id);
    view->TellPlatformViewSuspended(id, off, /*if_changed=*/false);
    ++notified;
  }
  ihs::log::debug("[FlutterView] view {}: {} {}/{} platform view(s)",
                  view->GetIndex(), suspended ? "suspended" : "resumed",
                  notified, ids.size());
#else
  // Platform views are a BUILD_COMPOSITOR feature; with it off there is
  // nothing to notify and the parked state is bookkeeping only.
  ihs::log::debug("[FlutterView] view {}: {} (no platform views built)",
                  view->GetIndex(), suspended ? "suspended" : "resumed");
#endif
}

}  // namespace

void FlutterView::TellPlatformViewSuspended(
    [[maybe_unused]] const int32_t id,
    [[maybe_unused]] const bool suspended,
    [[maybe_unused]] const bool if_changed) {
#if BUILD_COMPOSITOR
  auto* registry = GetPlatformViewRegistry();
  if (registry == nullptr) {
    return;
  }
  // A platform view starts out told nothing, which it reads as not suspended.
  const auto [it, fresh] = m_pv_told_suspended.try_emplace(id, false);
  if (if_changed && it->second == suspended) {
    return;
  }
  if (!registry->SetSuspended(id, suspended)) {
    // Gone, or it takes no such call: nothing to remember.
    m_pv_told_suspended.erase(it);
    return;
  }
  it->second = suspended;
#endif
}

void FlutterView::SetSuspended(const bool suspended) {
  if (m_suspended == suspended) {
    return;  // repeated output events must not re-notify plugins
  }
  m_suspended = suspended;

  // Frame production first, because it cannot fail and does not depend on the
  // engine: withholding the vsync baton means Flutter asked for a frame and
  // gets no answer, so nothing is built, rastered or scanned out. Unparking
  // hands back the baton that was being held.
  if (m_backend) {
    m_backend->SetVsyncParked(suspended);
  }

  // Then the plugins, which is best-effort. m_suspended is deliberately NOT
  // conditional on this posting: it is what SetVsyncParked was told, and
  // leaving it unset on a failed post would strand the view parked -- a later
  // Resume() would see !m_suspended, return early, and never unpark.
  if (!PostToPlatformThread(
          [this, suspended] { NotifySuspended(this, suspended); })) {
    // No running engine means no plugin can have registered yet, so there is
    // nobody to tell; in practice this is shutdown. Say so rather than
    // leaving a silent gap between the view's state and the plugins'.
    ihs::log::warn(
        "[FlutterView] view {}: {} with no running engine; platform views were "
        "not notified",
        m_index, suspended ? "suspended" : "resumed");
  }
}

void FlutterView::Suspend() {
  SetSuspended(true);
}

void FlutterView::Resume() {
  SetSuspended(false);
}

bool FlutterView::PostToPlatformThread(std::function<void()> fn) const {
  if (!m_flutter_engine) {
    return false;
  }
  auto* runner = m_flutter_engine->GetPlatformTaskRunner();
  if (runner == nullptr || runner->GetStrandContext() == nullptr) {
    return false;
  }
  asio::post(*runner->GetStrandContext(), std::move(fn));
  return true;
}

bool FlutterView::NotifyLowMemory() const {
  return m_flutter_engine && m_flutter_engine->NotifyLowMemoryWarning();
}

PlatformViewRegistry* FlutterView::GetPlatformViewRegistry() const {
  if (!m_flutter_engine) {
    return nullptr;  // before Initialize(); no plugin can be registered yet
  }
  auto* state = m_flutter_engine->GetEngineState();
  return state == nullptr ? nullptr : state->platform_view_registry.get();
}

TaskRunner* FlutterView::GetPlatformTaskRunner() const {
  return m_flutter_engine ? m_flutter_engine->GetPlatformTaskRunner() : nullptr;
}

bool FlutterView::Initialize() {
  // Backend::Create returns null when the backend could not be built at all
  // (no descriptor for the key) or its factory failed to initialize the device.
  // Everything below dereferences it.
  if (!m_backend) {
    ihs::log::error("({}) no usable backend; view cannot start", m_index);
    return false;
  }

  // Engine / Dart VM switches -> command_line_argv. argv[0] is the app id.
  std::vector<const char*> m_command_line_args_c;
  m_command_line_args_c.reserve(m_config.view.engine_args.size() + 2);
  m_command_line_args_c.push_back(m_config.app_id.c_str());
  // The engine does not know the flutter tool's --no-enable-impeller and would
  // ignore it; pass the form it reads (#957).
  static constexpr char kImpellerOff[] = "--enable-impeller=false";
  for (const auto& arg : m_config.view.engine_args) {
    m_command_line_args_c.push_back(
        arg == kEngineSwitchNoImpeller ? kImpellerOff : arg.c_str());
  }

  // A jit_release kernel is built in product mode, so a debug-only framework
  // assert throws when it runs ("_focusDebug was called in Release mode"). The
  // engine turns Dart asserts off by itself only for AOT code, and does not
  // report which kind of JIT engine it is, so the config says (#977). The
  // switch is harmless to an AOT engine, which Engine reports once it has
  // loaded the library and can tell.
  static constexpr char kDisableDartAsserts[] = "--disable-dart-asserts";
  const bool jit_release =
      m_config.view.runtime_mode == Configuration::kRuntimeModeJitRelease;
  if (jit_release) {
    const auto& args = m_config.view.engine_args;
    if (std::find(args.begin(), args.end(), kDisableDartAsserts) ==
        args.end()) {
      m_command_line_args_c.push_back(kDisableDartAsserts);
    }
  }

#if BUILD_BACKEND_HEADLESS_EGL
  // The headless-EGL encode backend requires Impeller. Under the Skia GL
  // renderer a startup race in the raster cache intermittently drops static
  // layers -- e.g. a whole-run black background on ~half of cold starts --
  // because a cached layer image is captured empty. Impeller GLES has no such
  // cache and paints the full layer tree every frame, which is also what an
  // encoder wants. Default it on for this backend unless the deployment pinned
  // the flag either way (e.g. --enable-impeller=false or --no-enable-impeller
  // to opt back into Skia). The literal has static
  // storage, so its pointer stays valid for the synchronous Engine
  // construction.
  static constexpr char kImpellerSwitch[] = "--enable-impeller";
  if (dynamic_cast<HeadlessEglBackend*>(m_backend.get()) != nullptr) {
    const auto& args = m_config.view.engine_args;
    const bool pinned =
        std::any_of(args.begin(), args.end(), [](const std::string& a) {
          return a == kImpellerSwitch || a == kEngineSwitchNoImpeller ||
                 a.rfind("--enable-impeller=", 0) == 0;
        });
    if (!pinned) {
      m_command_line_args_c.push_back(kImpellerSwitch);
      ihs::log::info(
          "[FlutterView] headless-egl: enabling Impeller (Skia GL raster cache "
          "intermittently drops static layers on this path)");
    }
  }
#endif

  // Record which renderer the engine is about to start with, now that the
  // switch list is final -- the headless-egl branch above can have added one.
  // Backends read this from callbacks that take no arguments and run later
  // (Backend::GetCompositorConfig), so it has to be looked up, not handed over.
  {
    std::vector<std::string> final_switches;
    final_switches.reserve(m_command_line_args_c.size());
    for (size_t i = 1; i < m_command_line_args_c.size(); ++i) {
      final_switches.emplace_back(m_command_line_args_c[i]);
    }
    const bool impeller = EngineSwitchesEnableImpeller(final_switches);
    ihs::engine_switches::SetImpellerActive(impeller);
    if (impeller) {
      ihs::log::info("[FlutterView] renderer: Impeller");
    }
  }

  // Arguments to the Dart entrypoint main(List<String>) -> dart_entrypoint_argv
  // (no argv[0] convention).
  //
  // The view's own name goes in ahead of the configured ones. An application
  // cannot work out which view it is -- every instance of a bundle runs the
  // same code -- and it needs to, because two instances otherwise claim the
  // same namespace for the tools they declare and the second one loses. This
  // is the same name that addresses the view's semantics tree, so an agent
  // reading a tree and calling a tool sees one identity rather than two.
  const std::string view_arg = "--ihs-view=" + m_name;
  std::vector<const char*> m_dart_entrypoint_args_c;
  m_dart_entrypoint_args_c.reserve(m_config.view.dart_args.size() + 1);
  m_dart_entrypoint_args_c.push_back(view_arg.c_str());
  for (const auto& arg : m_config.view.dart_args) {
    m_dart_entrypoint_args_c.push_back(arg.c_str());
  }

#if BUILD_ACCESSIBILITY
  m_accessibility_tree = std::make_shared<AccessibilityTree>();
  m_state->engine_state->accessibility_tree = m_accessibility_tree.get();
#endif

  m_flutter_engine = std::make_shared<Engine>(
      this, m_index, m_name, m_command_line_args_c, m_dart_entrypoint_args_c,
      m_config.view.bundle_path,
      m_config.view.accessibility_features.value_or(0),
      m_config.view.merge_render_platform.value_or(false),
      m_config.enable_mcp.value_or(false),
      m_config.mcp_allowed_tools.value_or(std::vector<std::string>{}),
      m_config.mcp_allowed_tools.has_value(), jit_release);

  m_state->engine = m_flutter_engine.get();

  // Hand engine_state ownership to Engine so it survives
  // FlutterEngineDeinitialize. m_state->engine_state stays as a raw
  // pointer — same target, different owner.
  m_flutter_engine->TakeEngineState(std::move(m_pending_engine_state));

  m_flutter_engine->Run(m_state->engine_state);

  if (!m_flutter_engine->IsRunning()) {
    ihs::log::error("({}) failed to run engine", m_index);
    return false;
  }

  // Hand the engine handle + platform task runner to the backend so
  // post-Engine::Run lifecycle hooks (DRM's OnSessionResumed →
  // ScheduleFrame; WaylandEgl's wp_presentation_feedback dispatch) can
  // marshal back to the FlutterEngineRun thread without a dynamic_cast.
  // Backends that don't need either inherit no-op defaults from Backend.
  if (m_backend) {
    m_backend->SetEngineHandle(m_flutter_engine->GetFlutterEngine());
    m_backend->SetPlatformTaskRunner(m_flutter_engine->GetPlatformTaskRunner());
  }

#if BUILD_BACKEND_DRM_KMS_EGL
  // A DRM connector that comes back at a different extent: the backend rebuilds
  // its scanout surfaces on the raster thread and calls this once it has, on
  // the platform strand. The engine's viewport is still sized to the old extent
  // at that point and nothing else re-measures it, so the window metrics have
  // to be re-sent -- the display metadata alone only tells Flutter the size, it
  // does not resize the view (#765).
  if (auto* drm_backend = dynamic_cast<DrmBackend*>(m_backend.get())) {
    drm_backend->SetExtentAdoptedHandler([this]() { ResizeToOutput(); });
  }
#endif
#if BUILD_BACKEND_DRM_KMS_VULKAN
  if (auto* vk = dynamic_cast<VulkanDrmBackend*>(m_backend.get())) {
    vk->SetExtentRevertedHandler([this]() { ResizeToOutput(); });
  }
#endif

  // notify display update. The extent, the rate precedence and the scale all
  // come from the shared resolver, so the re-notify in UpdateDisplayMetadata
  // reports the same shape this did (#760).
  const homescreen::ViewExtent extent = ResolveViewExtent();
  const FlutterEngineDisplay display = homescreen::MakeDisplayMetadata(
      m_backend ? m_backend->RefreshRateHz() : 0.0,
      m_display->GetRefreshRate(static_cast<uint32_t>(m_index)), extent,
      PixelRatio());
  NotifyDisplays(display);
  ihs::log::info("Display metadata: {}x{} logical -> {}x{} px, pixel_ratio={}",
                 extent.width, extent.height, display.width, display.height,
                 display.device_pixel_ratio);

  // Update for Binary Messenger
  m_state->engine_state->flutter_engine = m_flutter_engine->GetFlutterEngine();
  m_state->engine_state->platform_task_runner =
      m_flutter_engine->GetPlatformTaskRunner();

  // Wire engine and text input plugin into the key event handler now that the
  // engine is running and the platform task runner is available.
  // Use the cached raw pointer set in the constructor instead of a
  // dynamic_cast + assert that silently breaks in release builds on re-order.
  m_key_event_handler->SetEngine(m_flutter_engine.get());
  m_key_event_handler->SetTextInputPlugin(m_state->text_input_plugin.get());

  // update view
  m_state->view = m_state->view_wrapper->view = this;

  // Runtime backend dispatch for first-frame wiring. Wayland: the
  // WaylandWindow's xdg configure triggers the initial window-metrics event, so
  // just route engine events by surface pointer. DRM/software: there is no
  // WaylandWindow, so Flutter never learns the viewport size on its own — send
  // the window metrics explicitly or the first frame is never scheduled.
  bool handled_by_wayland = false;
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  if (m_wayland_window) {
    if (auto* wl = dynamic_cast<Display*>(m_display.get())) {
      wl->SetEngine(m_wayland_window->GetBaseSurface(), m_flutter_engine.get());
    }
    m_wayland_window->SetEngine(m_flutter_engine);
    // An added view's window joins the engine now it runs: its surface routes
    // input to its view, and SetEngine adds the view at the window's size.
    if (auto* wl = dynamic_cast<Display*>(m_display.get())) {
      for (const auto& view : m_added_views) {
        if (view.window) {
          JoinAddedView(*wl, view);
        }
      }
    }
    handled_by_wayland = true;
  }
#endif
  if (!handled_by_wayland) {
    // The configured [view] pixel_ratio is otherwise only reported through
    // NotifyDisplayUpdate; the window metrics are what Flutter lays out with.
    m_flutter_engine->SetInitialPixelRatio(PixelRatio());
    const auto result = m_flutter_engine->SetWindowSize(
        static_cast<size_t>(extent.height), static_cast<size_t>(extent.width));
    ihs::log::info("[FlutterView] SendWindowMetrics {}x{} result={}",
                   extent.width, extent.height, static_cast<int>(result));
#if BUILD_BACKEND_SOFTWARE
    // Match the seat's pointer-clamp viewport to the rendered size so the
    // pointer (and the software cursor) share the framebuffer coordinate space,
    // and hand the display's cursor to the sink (which composites it).
    if (auto* sw_display = dynamic_cast<SoftwareDisplay*>(m_display.get())) {
      sw_display->SetViewportSize(extent.width, extent.height);
      if (auto* sw_backend = dynamic_cast<SoftwareBackend*>(m_backend.get())) {
        sw_backend->SetCursor(sw_display->cursor());
      }
    }
#endif
  }

  // This one engine drives additional outputs on the same DRM card.
  // Each was set up as a compositor bound to view id 1..N in the backend; now
  // that the engine is running, attach those views so Flutter builds and
  // presents them. The backend's present_view_callback routes each view to its
  // compositor/CRTC.
  // Each view is on a display of its own, published above, at its own
  // output's pixel ratio.
  if (m_backend) {
    for (const auto& v : m_backend->AdditionalViews()) {
      const double pixel_ratio =
          OutputPixelRatio(v.view_id, DensityOf(v.physical));
      const auto r =
          m_flutter_engine->AddView(v.view_id, v.width, v.height, pixel_ratio,
                                    homescreen::DisplayIdForView(v.view_id));
      ihs::log::info(
          "[FlutterView] AddView id={} {}x{} pixel_ratio={} display={} "
          "result={}",
          v.view_id, v.width, v.height, pixel_ratio,
          homescreen::DisplayIdForView(v.view_id), static_cast<int>(r));
    }
  }

  IHS_DEBUG("({}) Engine running...", m_index);
  return true;
}

homescreen::ViewExtent FlutterView::ResolveViewExtent() const {
  // Resolve the engine's render extent from whichever backend is active at
  // RUNTIME. Each compiled backend gets a chance to report its resolved size
  // (DRM/software adopt the panel's native mode so fullscreen gets mode dims;
  // Wayland uses the window size); fall back to the configured dims. Runtime
  // dispatch so any combination of backends compiled into one binary works.
  homescreen::ViewExtent extent{};
  bool size_resolved = false;
#if BUILD_BACKEND_DRM_KMS_EGL
  if (auto* drm = dynamic_cast<DrmBackend*>(m_backend.get())) {
    extent.width = static_cast<int32_t>(drm->width());
    extent.height = static_cast<int32_t>(drm->height());
    size_resolved = true;
  }
#endif
#if BUILD_BACKEND_DRM_KMS_VULKAN
  if (!size_resolved) {
    if (auto* drm = dynamic_cast<VulkanDrmBackend*>(m_backend.get())) {
      extent.width = static_cast<int32_t>(drm->width());
      extent.height = static_cast<int32_t>(drm->height());
      size_resolved = true;
    }
  }
#endif
#if BUILD_BACKEND_SOFTWARE
  if (!size_resolved) {
    if (auto* sw_backend = dynamic_cast<SoftwareBackend*>(m_backend.get())) {
      extent.width = static_cast<int32_t>(sw_backend->width());
      extent.height = static_cast<int32_t>(sw_backend->height());
      size_resolved = true;
    }
  }
#endif
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  if (!size_resolved && m_wayland_window) {
    const auto sz = m_wayland_window->GetSize();
    extent.width = static_cast<int32_t>(sz.first);
    extent.height = static_cast<int32_t>(sz.second);
    size_resolved = true;
  }
#endif
  if (!size_resolved) {
    extent.width =
        static_cast<int32_t>(m_config.view.width.value_or(kDefaultViewWidth));
    extent.height =
        static_cast<int32_t>(m_config.view.height.value_or(kDefaultViewHeight));
  }
  // DRM/software report native mode dims (already physical, scale 1); a
  // Wayland window reports logical dims — convert with its surface scale so
  // Flutter sees the display in physical pixels (issue #150).
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  if (m_wayland_window) {
    extent.scale = m_wayland_window->GetScale();
  }
#endif
  return extent;
}

std::optional<double> FlutterView::ReResolvePixelRatio() {
  // pixel_ratio, when set, does not move; without reference_dpi nothing
  // depends on the panel.
  if (m_config.view.pixel_ratio.has_value() ||
      !m_config.view.reference_dpi.has_value()) {
    return std::nullopt;
  }
  const double before = ConfiguredPixelRatio();
  ResolveAutoPixelRatio();
  const double after = ConfiguredPixelRatio();
  // A ratio the app set stays until the app resets it.
  if (after == before || AppPixelRatio(0).has_value()) {
    return std::nullopt;
  }
  ihs::log::info("[FlutterView] pixel ratio {:.2f} -> {:.2f}", before, after);
  return after;
}

void FlutterView::ResizeToOutput() {
  // Resolved again here so it holds whatever PhysicalSize() said when the
  // change was queued; SetWindowSize sends it with the new extent.
  if (const std::optional<double> ratio = ReResolvePixelRatio()) {
    m_flutter_engine->SetInitialPixelRatio(*ratio);
  }
  const homescreen::ViewExtent extent = ResolveViewExtent();
  const auto result = m_flutter_engine->SetWindowSize(
      static_cast<size_t>(extent.height), static_cast<size_t>(extent.width));
  ihs::log::info(
      "[FlutterView] output resized: SendWindowMetrics {}x{} "
      "result={}",
      extent.width, extent.height, static_cast<int>(result));
  m_display->OnViewOutputChanged(m_state->engine_state->view_controller, 0,
                                 std::make_pair(extent.width, extent.height));
  UpdateDisplayMetadata();
}

bool FlutterView::OnOutputReconfigured() {
  if (m_backend == nullptr || !m_backend->OnOutputReconfigured()) {
    return false;
  }
  // The output may now be a different panel, so a ratio taken from its
  // density has to be taken again. Added views are not this output; they
  // follow their own connectors (OnAdditionalOutputChanged).
  const bool running = m_flutter_engine && m_flutter_engine->IsRunning();
#if BUILD_BACKEND_DRM_KMS_VULKAN
  // The backend brings a new extent in with the first frame drawn at it, so
  // the view is resized now; it sends the display metadata too.
  if (running && dynamic_cast<VulkanDrmBackend*>(m_backend.get()) != nullptr) {
    ResizeToOutput();
    return false;
  }
#endif
  const std::optional<double> ratio = ReResolvePixelRatio();
#if BUILD_BACKEND_DRM_KMS_EGL
  // An extent change still to be adopted brings its own window metrics and
  // display metadata (the extent-adopted handler): only record the ratio for
  // them, so Flutter is not laid out once at the old size with the new
  // panel's ratio, and tell the caller to hold the metadata, which would
  // otherwise carry that ratio ahead of the window metrics.
  if (const auto* drm = dynamic_cast<const DrmBackend*>(m_backend.get());
      drm != nullptr && drm->ExtentChangePending()) {
    if (ratio.has_value() && running) {
      m_flutter_engine->SetInitialPixelRatio(*ratio);
    }
    return false;
  }
#endif
  if (ratio.has_value() && running) {
    // The window metrics carry the ratio Flutter lays out with; the caller
    // re-sends the display metadata.
    m_flutter_engine->SetPixelRatio(*ratio);
  }
  return true;
}

bool FlutterView::BringBackAdditionalOutput(const std::string_view output_name,
                                            const std::string_view device) {
  if (!m_backend || !m_flutter_engine || !m_flutter_engine->IsRunning()) {
    return false;
  }
  // A parked output back first: it needs its view, and a frame, whatever its
  // mode now is.
  if (const auto back =
          m_backend->OnAdditionalOutputReturned(output_name, device)) {
    UpdateDisplayMetadata();
    const double pixel_ratio =
        OutputPixelRatio(back->view_id, DensityOf(back->physical));
    const auto removed = std::find(m_unplugged_views.begin(),
                                   m_unplugged_views.end(), back->view_id);
    const bool was_removed = removed != m_unplugged_views.end();
    FlutterEngineResult r;
    if (was_removed) {
      m_unplugged_views.erase(removed);
      r = m_flutter_engine->AddView(
          back->view_id, back->width, back->height, pixel_ratio,
          homescreen::DisplayIdForView(back->view_id));
    } else {
      r = m_flutter_engine->SetViewSize(
          back->view_id, back->width, back->height, pixel_ratio,
          homescreen::DisplayIdForView(back->view_id));
    }
    m_display->OnViewOutputChanged(
        m_state->engine_state->view_controller, back->view_id,
        std::make_pair(static_cast<int32_t>(back->width),
                       static_cast<int32_t>(back->height)));
    // An idle app asks for no frame of its own, and the output would stay
    // dark until it did.
    m_flutter_engine->ScheduleFrame();
    ihs::log::info(
        "[FlutterView] view {}: '{}' is back at {}x{}; {} (result={})",
        back->view_id, output_name, back->width, back->height,
        was_removed ? "added it back" : "presenting again",
        static_cast<int>(r));
    return true;
  }
  return false;
}

void FlutterView::OnAdditionalOutputChanged(const std::string_view output_name,
                                            const std::string_view device) {
  if (!m_backend || !m_flutter_engine || !m_flutter_engine->IsRunning() ||
      BringBackAdditionalOutput(output_name, device)) {
    return;
  }
  const auto spec =
      m_backend->OnAdditionalOutputReconfigured(output_name, device);
  if (!spec.has_value()) {
    return;
  }
  // The display first, so its refresh is current when the view's metrics
  // arrive.
  UpdateDisplayMetadata();
  const auto r = m_flutter_engine->SetViewSize(
      spec->view_id, spec->width, spec->height,
      OutputPixelRatio(spec->view_id, DensityOf(spec->physical)),
      homescreen::DisplayIdForView(spec->view_id));
  m_display->OnViewOutputChanged(
      m_state->engine_state->view_controller, spec->view_id,
      std::make_pair(static_cast<int32_t>(spec->width),
                     static_cast<int32_t>(spec->height)));
  ihs::log::info(
      "[FlutterView] view {} on '{}': SendWindowMetrics {}x{} "
      "result={}",
      spec->view_id, output_name, spec->width, spec->height,
      static_cast<int>(r));
}

void FlutterView::OnAdditionalOutputRemoved(const std::string_view output_name,
                                            const std::string_view device) {
  if (!m_backend) {
    return;
  }
  const auto view_id =
      m_backend->OnAdditionalOutputRemoved(output_name, device);
  if (!view_id.has_value()) {
    return;
  }
  // Before the view goes: what the pointer has open on it ends first.
  m_display->OnViewOutputChanged(m_state->engine_state->view_controller,
                                 *view_id, std::nullopt);
  const auto& outputs = m_config.view.additional_outputs;
  const auto index = static_cast<size_t>(*view_id - 1);
  const bool teardown = *view_id >= 1 && index < outputs.size() &&
                        outputs[index].on_disconnect ==
                            homescreen::OutputMatch::OnDisconnect::kTeardown;
  if (!teardown || !m_flutter_engine || !m_flutter_engine->IsRunning()) {
    ihs::log::info(
        "[FlutterView] view {}: '{}' went away; not presenting it until it "
        "is back",
        *view_id, output_name);
    return;
  }
  const auto r = m_flutter_engine->RemoveView(*view_id);
  if (r == kSuccess) {
    m_unplugged_views.push_back(*view_id);
  }
  ihs::log::info(
      "[FlutterView] view {}: '{}' went away; removed it from the engine until "
      "it is back (on_disconnect = teardown, result={})",
      *view_id, output_name, static_cast<int>(r));
}

void FlutterView::SyncAddedViews() {
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  auto* wl = dynamic_cast<Display*>(m_display.get());
  if (wl == nullptr || m_added_views.empty()) {
    return;
  }
  auto* provider = wl->GetOutputProvider();
  if (provider == nullptr) {
    return;
  }
  const bool running = m_flutter_engine && m_flutter_engine->IsRunning();
  const auto outputs = provider->EnumerateOutputs();
  bool changed = false;
  for (auto& view : m_added_views) {
    if (!view.usable) {
      continue;
    }
    // By handle, not name: a wl_output older than v4 has no name, and every
    // output would then look like the first.
    const auto& entry =
        m_config.view.additional_outputs[static_cast<size_t>(view.view_id - 1)];
    const auto r = homescreen::ResolveOutputDetailed(
        entry, outputs, homescreen::BackendFamily::kWayland);
    const uint64_t want =
        r.bound() && wl->WlOutputIndexForHandle(r.handle) ? r.handle : 0;
    if (view.window && view.output == want) {
      continue;
    }
    if (view.window) {
      ihs::log::info("[FlutterView] view {}: {}; removing it", view.view_id,
                     want == 0 ? "its output went away"
                               : "it belongs on another output now");
      // Released too: a Vulkan swapchain's destroy makes a roundtrip in the
      // WSI, which would wait on the reactor's read just as a new window's
      // configure does.
      wl->WithoutPendingRead([&] { DropAddedView(view); });
      changed = true;
    }
    bool created = false;
    if (want != 0) {
      wl->WithoutPendingRead(
          [&] { created = CreateAddedWindow(*wl, view, want); });
    }
    if (created && running) {
      // The display first: the view's metrics name it, and an app looking
      // its view's display up as the view arrives must find it.
      UpdateDisplayMetadata();
      JoinAddedView(*wl, view);
      changed = false;  // displays are current
    } else if (created) {
      changed = true;
    }
  }
  if (changed && running) {
    UpdateDisplayMetadata();
  }
#endif
}

void FlutterView::UpdateDisplayMetadata() const {
  if (!m_flutter_engine || !m_flutter_engine->IsRunning()) {
    return;
  }
  // The display's own rate is per output on Wayland, so ask about the output
  // the surface is on rather than this view's index. DRM and software ignore
  // the index, and it is only a fallback for them anyway (#732).
  auto output_index = static_cast<uint32_t>(m_index);
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  if (m_wayland_window) {
    output_index = m_wayland_window->GetOutputIndex();
  }
#endif
  const homescreen::ViewExtent extent = ResolveViewExtent();
  const FlutterEngineDisplay display = homescreen::MakeDisplayMetadata(
      m_backend ? m_backend->RefreshRateHz() : 0.0,
      m_display->GetRefreshRate(output_index), extent, PixelRatio());
  NotifyDisplays(display);
  ihs::log::debug("Display metadata: {}x{} logical -> {}x{} px, pixel_ratio={}",
                  extent.width, extent.height, display.width, display.height,
                  display.device_pixel_ratio);
}

void FlutterView::RunTasks() {
  // The Flutter platform task runner drains expired engine tasks on its own
  // asio strand (see TaskRunner::QueueFlutterTask), so there is nothing to pump
  // for the engine here.
#ifdef ENABLE_PLUGIN_COMP_SURF
  for (auto const& surface : m_comp_surf) {
    surface.second->RunTask();
  }
#endif

  // Flush any coalesced pointer events on every wake. The main loop is now
  // event-driven (woken by Engine::CoalesceMouseEvent/CoalesceTouchEvent), so
  // there is no per-frame busy-loop to throttle against — flushing
  // immediately minimizes input latency, and SendPointerEvents() no-ops when
  // the queue is empty. Events that arrive in a burst are still coalesced in
  // Engine::m_pointer_events between wakes.
  m_flutter_engine->SendPointerEvents();
}

// Non-static by design: reads m_comp_surf when ENABLE_PLUGIN_COMP_SURF is on.
// In builds without it the body is constant, which clang-tidy flags — suppress
// it rather than splitting the definition per configuration.
// NOLINTNEXTLINE(readability-convert-member-functions-to-static)
bool FlutterView::NeedsPeriodicPump() const {
#ifdef ENABLE_PLUGIN_COMP_SURF
  return !m_comp_surf.empty();
#else
  return false;
#endif
}

#ifdef ENABLE_PLUGIN_COMP_SURF
size_t FlutterView::CreateSurface(void* h_module,
                                  const std::string& assets_path,
                                  const std::string& cache_folder,
                                  const std::string& misc_folder,
                                  CompositorSurface::PARAM_SURFACE_T type,
                                  CompositorSurface::PARAM_Z_ORDER_T z_order,
                                  CompositorSurface::PARAM_SYNC_T sync,
                                  int width,
                                  int height,
                                  int32_t x,
                                  int32_t y) {
  const auto tStart = std::chrono::steady_clock::now();

  auto index = static_cast<int64_t>(m_comp_surf.size());
  m_comp_surf[index] = std::make_unique<CompositorSurface>(
      index, std::dynamic_pointer_cast<Display>(m_display), m_wayland_window,
      h_module, assets_path, cache_folder, misc_folder, type, z_order, sync,
      width, height, x, y);

  m_comp_surf[index]->InitializePlugin();

  // A surface may be created while the main loop is blocked idle; wake it so
  // it re-evaluates NeedsPeriodicPump() and starts ticking the plugin.
  MainLoopWaker::instance().Wake();

  const auto tEnd = std::chrono::steady_clock::now();
  const auto tDiff =
      std::chrono::duration<double, std::milli>(tEnd - tStart).count();
  ihs::log::info("comp surf init: {}", static_cast<float>(tDiff));

  return static_cast<size_t>(index);
}

void FlutterView::DisposeSurface(int64_t key) {
  m_comp_surf[key]->StopFrames();
  m_comp_surf[key]->Dispose(m_comp_surf[key].get());
  m_comp_surf[key].reset();

  m_comp_surf.erase(key);
}

void* FlutterView::GetSurfaceContext(int64_t index) {
  void* res = nullptr;
  if (m_comp_surf.find(index) != m_comp_surf.end()) {
    res = m_comp_surf[index]->GetContext();
  }
  return res;
}
#endif

#ifdef ENABLE_PLUGIN_COMP_REGION
void FlutterView::ClearRegion(const std::string& type) const {
  // A NULL wl_region causes the pending input/opaque region to be set to empty.
  if (type == "input") {
    wl_surface_set_input_region(m_wayland_window->GetBaseSurface(), nullptr);
  } else if (type == "opaque") {
    wl_surface_set_opaque_region(m_wayland_window->GetBaseSurface(), nullptr);
  }
}

void FlutterView::SetRegion(
    const std::string& type,
    const std::vector<CompositorRegionPlugin::REGION_T>& regions) const {
  const auto compositor =
      dynamic_cast<Display*>(m_display.get())->GetCompositor();
  const auto base_region = wl_compositor_create_region(compositor);

  for (auto const& region : regions) {
    IHS_DEBUG("Set Region: type: {}, x: {}, y: {}, width: {}, height: {}", type,
              region.x, region.y, region.width, region.height);
    wl_region_add(base_region, region.x, region.y, region.width, region.height);
  }

  if (type == "input") {
    wl_surface_set_input_region(m_wayland_window->GetBaseSurface(),
                                base_region);
  } else if (type == "opaque") {
    wl_surface_set_opaque_region(m_wayland_window->GetBaseSurface(),
                                 base_region);
  }
  // Setting the pending input/opaque region has copy semantics,
  // and the wl_region object can be destroyed immediately.
  wl_region_destroy(base_region);
}
#endif

#if BUILD_COMPOSITOR
void FlutterView::RegisterCompositorSurface(
    FlutterPlatformViewIdentifier id,
    std::shared_ptr<ICompositorSurface> surface) {
  if (!m_backend) {
    return;
  }
  if (surface) {
    m_backend->RegisterCompositorSurface(id, std::move(surface));
  } else {
    m_backend->UnregisterCompositorSurface(id);
  }
}

void FlutterView::UnregisterCompositorSurface(
    FlutterPlatformViewIdentifier id) {
  if (!m_backend) {
    return;
  }
  m_backend->UnregisterCompositorSurface(id);
}

void FlutterView::ResizeCompositorSurface(FlutterPlatformViewIdentifier id,
                                          int32_t width,
                                          int32_t height) {
  if (!m_backend) {
    return;
  }
  m_backend->ResizeCompositorSurface(id, width, height);
}
#endif
#if BUILD_WATCHDOG
void FlutterView::PetWatchdogViaCallback() {
  if (m_flutter_engine) {
    m_flutter_engine->PetWatchdogViaCallback();
  }
}
#endif