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

#include <atomic>
#include <memory>
#include <set>
#include <string>

#include "backend/backend.h"
#include "display/scale_policy.h"
#include "wayland/shell/wayland_shell.h"

// workaround for Wayland macro not compiling in C++
#define WL_ARRAY_FOR_EACH(pos, array, type)                             \
  for (pos = (type)(array)->data;                                       \
       (const char*)pos < ((const char*)(array)->data + (array)->size); \
       (pos)++)

class Backend;

struct wl_proxy;

class Display;

class Engine;

class FlutterView;

class WaylandWindow {
 public:
  // a normal surface role is a regular application; a window_bg, window_panel
  // are part of the client shell UI for AGL; for window_panel only the height
  // has any meaning, while window_bg will literally be the entire output
  enum window_type {
    WINDOW_NORMAL,
    WINDOW_BG,
    WINDOW_PANEL_TOP,
    WINDOW_PANEL_BOTTOM,
    WINDOW_PANEL_LEFT,
    WINDOW_PANEL_RIGHT
  };

  WaylandWindow(size_t index,
                std::shared_ptr<Display> display,
                const std::string& type,
                wl_output* output,
                uint32_t output_index,
                std::string app_id,
                bool fullscreen,
                int32_t width,
                int32_t height,
                double pixel_ratio,
                uint32_t activation_area_x,
                uint32_t activation_area_y,
                uint32_t activation_area_width,
                uint32_t activation_area_height,
                Backend* backend,
                uint32_t ivi_surface_id,
                FlutterView* view = nullptr,
                int64_t view_id = 0);

  ~WaylandWindow();

  WaylandWindow(const WaylandWindow&) = delete;

  const WaylandWindow& operator=(const WaylandWindow&) = delete;

  /**
   * @brief Set Engine
   * @param[in] engine Engine
   * @return void
   * @relation
   * wayland
   */
  void SetEngine(const std::shared_ptr<Engine>& engine);

  /**
   * @brief activate a system cursor
   * @param[in] device Device
   * @param[in] kind Kind of a cursor
   * @return bool
   * @retval true Success
   * @retval false Failure
   * @relation
   * platform
   */
  [[nodiscard]] bool ActivateSystemCursor(int32_t device,
                                          const std::string& kind) const;

  /**
   * @brief Get Base Surface
   * @return wl_surface*
   * @retval Base surface
   * @relation
   * wayland
   */
  [[nodiscard]] wl_surface* GetBaseSurface() const { return m_base_surface; }

  /**
   * @brief Get window_type
   * @param[in] type Window type
   * @return window_type
   * @retval WINDOW_NORMAL
   * @retval WINDOW_BG
   * @retval WINDOW_PANEL_TOP
   * @retval WINDOW_PANEL_BOTTOM
   * @retval WINDOW_PANEL_LEFT
   * @retval WINDOW_PANEL_RIGHT
   * @relation
   * wayland, agl-shell
   */
  static window_type get_window_type(const std::string& type);

  /**
   * @brief The compositor asked window @p index to close (xdg_toplevel.close).
   *
   * Ends the shell. A window is a view of the one engine, so there is no
   * closing one and keeping the rest.
   */
  static void HandleCompositorClose(size_t index);

  /**
   * @brief GetSize
   * @retval std::pair<int32_t, int32_t> width, height
   * @relation
   * wayland
   */
  std::pair<int32_t, int32_t> GetSize() {
    return std::pair<int32_t, int32_t>{m_geometry.width, m_geometry.height};
  }

  // Effective surface scale: buffer pixels per surface-local (logical) unit.
  // Fractional when the compositor speaks wp_fractional_scale_v1, otherwise
  // the integer wl_output scale, otherwise 1.
  [[nodiscard]] double GetScale() const { return m_scale.load(); }

  [[nodiscard]] uint32_t GetOutputIndex() const { return m_output_index; }

  // The Flutter view this window shows: 0 for the view's own window, N for
  // the window of [[view.output]] entry N+1 (#963).
  [[nodiscard]] int64_t ViewId() const { return m_view_id; }

  // An added view's window has a render target and is in the engine. False
  // when the backend could not give it a target, or once the compositor
  // closed it.
  [[nodiscard]] bool ViewLive() const { return m_view_live; }

  // An added view only: take the view out of the engine and stop routing
  // input to this surface, ahead of destroying the window (its output went
  // away). A no-op for view 0 and for a view already gone.
  void LeaveEngine();

  [[nodiscard]] double PixelRatio() const {
    return m_pixel_ratio.load() * m_scale.load();
  }
  // The ratio before the output scale. Any thread.
  [[nodiscard]] double BasePixelRatio() const { return m_pixel_ratio.load(); }
  // Event-loop thread: size the window to @p size surface-local (logical) px,
  // from ihs/platform resize (#953), and tell Flutter; nullopt goes back to
  // the size it had before the app first resized it. A fullscreen or
  // maximized window is the compositor's to size: false.
  bool RequestSize(std::optional<std::pair<int32_t, int32_t>> size);
  // Whether RequestSize can take: not fullscreen or maximized as of the last
  // configure. Any thread.
  [[nodiscard]] bool Resizable() const {
    return !m_fullscreen.load() && !m_maximized.load();
  }

  // Platform thread: a new base ratio from ihs/platform setPixelRatio
  // (#953). Kept for every later metrics send, and sent now.
  void SetBasePixelRatio(double ratio);
  [[nodiscard]] int32_t PhysicalWidth() const { return PhysWidth(); }
  [[nodiscard]] int32_t PhysicalHeight() const { return PhysHeight(); }

  // Called from Display::NotifyOutputResized when wl_output.mode reports
  // new dimensions for output index @p output_index. Runs on the
  // wayland event thread. If this window is bound to that output and
  // its current geometry no longer fits, shrink to the new mode and
  // re-Resize the backend.
  void OnOutputResized(size_t output_index, int32_t new_w, int32_t new_h);

  // Called from Display::NotifyOutputScaleChanged on the wayland event
  // thread when a wl_output.done batch may have changed an output scale.
  // Fallback scale source only — ignored while wp_fractional_scale_v1 is
  // bound for this surface.
  void OnOutputScaleChanged(size_t output_index, int32_t new_scale);

 private:
  size_t m_index;
  std::shared_ptr<Display> m_display;
  wl_output* m_wl_output;
  uint32_t m_output_index;
  std::shared_ptr<Engine> m_flutter_engine;
  // The view's ratio before the output scale: configured, or set by the app
  // (#953). Atomic, with m_scale: read on the platform thread too.
  std::atomic<double> m_pixel_ratio;
  // Owning FlutterView (non-owning back-pointer; the view owns this window
  // and outlives it). Used to re-send Flutter display metadata on scale
  // change. Null in unit-test construction.
  FlutterView* m_view;
  int64_t m_view_id{0};
  bool m_view_live{false};
  // An added view is in the engine: AddView succeeded and the compositor has
  // not closed its window. A configure on the event thread reads it, so a
  // resize before AddView returns is not sent for a view the engine does not
  // know yet.
  std::atomic<bool> m_view_added{false};

  // Resize the render target to the current geometry and scale, and send the
  // engine the view's metrics: SetWindowSize for view 0 (inside the backend's
  // Resize), SetViewSize for an added view.
  void ResizeTarget();
  // An added view's window was closed by the compositor: take the view out of
  // the engine and drop its render target, and keep the shell running.
  void CloseAddedView();
  struct wl_surface* m_base_surface{};

  // A one-shot shm buffer committed on the background surface before the
  // engine has rendered anything, so the surface maps early. agl-compositor
  // marks an output ready from ivi_background_init() only if the background
  // has already mapped by then; a background whose first buffer arrives with
  // the first engine frame misses that and depends on the compositor's
  // flutter-embedder-quirk, which defaults off. Released once a real frame
  // replaces it.
  struct wl_buffer* m_placeholder_buffer{};
  void* m_placeholder_data{};
  size_t m_placeholder_size{};

  // Commit an opaque black buffer at the current geometry so the compositor
  // maps the surface now. No-op without wl_shm or on a failed allocation --
  // the quirk path still covers that, so a failure here costs nothing it did
  // not already cost.
  void MapBackgroundEarly();
  void ReleasePlaceholder();
  static void OnPlaceholderRelease(void* data, struct wl_buffer* buffer);
  static const struct wl_buffer_listener kPlaceholderListener;

  // --- surface scaling -------------------------------------------------
  // Current scale in 1/120 units — the source of truth (wp_fractional_scale
  // delivers it directly; integer wl_output.scale N maps to N*120). Buffer
  // size is ScalePolicy::ToBuffer(logical, m_scale_120): exact integer
  // round-half-up, the project's single normative rounding.
  int32_t m_scale_120{ivi::ScalePolicy::kUnityScale120};
  // Derived double (m_scale_120 / 120) for the FP-domain consumers: engine
  // pixel ratio, pointer scale, and the integer buffer_scale fallback.
  std::atomic<double> m_scale{1.0};
  // wp_viewport for m_base_surface (null without wp_viewporter). With a
  // viewport the buffer scale stays 1 and set_destination declares the
  // logical size — the fractional-capable path.
  wl_proxy* m_viewport{};
  // wp_fractional_scale_v1 listener (null when not advertised). While bound
  // it is the sole scale source; wl_output scale is ignored.
  struct FractionalScale;
  std::unique_ptr<FractionalScale> m_fractional_scale;
  // Fallback source: outputs the surface currently overlaps
  // (wl_surface.enter/leave). The applied scale is the max wl_output scale
  // in this set, so the surface stays sharp on the densest display it
  // touches instead of flickering as enter events race.
  std::set<uint32_t> m_entered_outputs;

  // Re-declare the buffer->surface mapping (viewport destination or
  // integer buffer scale) for the current geometry and scale. Must run
  // whenever either changes, before the next commit.
  void DeclareSurfaceMapping() const;

  // Round the current logical geometry to buffer pixels.
  [[nodiscard]] int32_t PhysWidth() const;
  [[nodiscard]] int32_t PhysHeight() const;

  // Single entry point for scale changes from any source, in 1/120 units.
  // Early-outs when unchanged; otherwise re-declares the surface mapping
  // (viewport destination or integer buffer scale), resizes the backend to
  // physical pixels, and pushes pixel-ratio / pointer-scale / display
  // metadata to the engine and view.
  void ApplyScale(int32_t scale_120);

  // Max wl_output scale over m_entered_outputs (m_output_index when empty),
  // expressed in 1/120 units (integer scale N -> N*120).
  [[nodiscard]] int32_t BestOutputScale120() const;
  // Non-owning. The backend (Backend) is owned by the FlutterView that created
  // this window and outlives it; the ctor receives a raw Backend*. Storing it
  // in a shared_ptr here would create a SECOND, independent ownership of the
  // same object (FlutterView owns the first) and double-free it on teardown.
  Backend* m_backend{};
  bool m_wait_for_configure{};

  uint32_t m_ivi_surface_id;
  // Written by configures on the event loop; read on the platform thread too
  // (Resizable).
  // The size before the app's first RequestSize, for a reset. Event loop.
  std::optional<std::pair<int32_t, int32_t>> m_size_before_app;
  std::atomic<bool> m_fullscreen{};
  std::atomic<bool> m_maximized{};
  bool m_resize{};
  bool m_activated{};
  struct {
    int32_t width;
    int32_t height;
  } m_geometry;
  struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
  } m_activation_area;
  struct {
    int32_t width;
    int32_t height;
  } m_window_size{};

  // Latest hint from xdg_toplevel.configure_bounds (output area minus
  // struts). 0 = no hint received.
  struct {
    int32_t width;
    int32_t height;
  } m_configure_bounds{};

  enum window_type m_type;
  std::string m_app_id;

  // The surface's role (xdg toplevel / ivi surface / simple-shell surface),
  // created and owned by the active compositor-protocol shell. Its internal
  // listener forwards configure/close through the WindowConfig callbacks.
  std::unique_ptr<ivi::ShellSurface> m_shell_surface;

  struct wl_callback* m_base_frame_callback{};

  static const struct wl_surface_listener m_base_surface_listener;

  /**
   * @brief Handle enter base surface event
   * @param[in,out] data Data of type Display
   * @param[in] surface No use
   * @param[in] output Output
   * @return void
   * @relation
   * wayland
   */
  static void handle_base_surface_enter(void* data,
                                        struct wl_surface* surface,
                                        struct wl_output* output);

  /**
   * @brief Handle leave base surface event
   * @param[in,out] data Data of type Display
   * @param[in] surface No use
   * @param[in] output Output
   * @return void
   * @relation
   * wayland
   */
  static void handle_base_surface_leave(void* data,
                                        struct wl_surface* surface,
                                        struct wl_output* output);

  /**
   * @brief handler for frame event of a base surface
   * @param[in] data Pointer to WaylandWindow type
   * @param[in] callback a callback for frame event
   * @param[in] time No use
   * @return void
   * @relation
   * wayland
   */
  static void on_frame_base_surface(void* data,
                                    struct wl_callback* callback,
                                    uint32_t time);

  static const struct wl_callback_listener m_base_surface_frame_listener;
};
