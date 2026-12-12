// Copyright 2020 Toyota Connected North America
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

#include "display.h"
#include "logging/logging.h"

#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <mutex>
#include <system_error>
#include <utility>

#include "config/common.h"
#include "cursor_kind.h"

#include "fractional_scale_v1_client.hpp"
#include "viewporter_client.hpp"

#include "asio/post.hpp"
#include "engine.h"
#include "window.h"

extern void KeyCallback(FlutterDesktopViewControllerState* view_state,
                        bool released,
                        xkb_keysym_t keysym,
                        uint32_t xkb_scancode,
                        uint32_t modifiers);

extern void KeymapChangedCallback(FlutterDesktopViewControllerState* view_state,
                                  xkb_keymap* keymap);

extern void FocusLostCallback(FlutterDesktopViewControllerState* view_state);

Display::Display(const bool enable_cursor,
                 const std::string& ignore_wayland_event,
                 std::string cursor_theme_name,
                 const std::vector<Configuration::Config>& configs)
    : m_enable_cursor(enable_cursor),
      m_cursor_theme_name(std::move(cursor_theme_name)) {
  IHS_TRACE("+ Display()");

  wayland_event_mask_update(ignore_wayland_event, m_wayland_event_mask);

  // Motion-to-photon profiling: feed the vsync provider's presented event when
  // enabled. The input side is fed from the pointer/touch handlers (NoteInput).
  m_m2p_enabled = profiling::MotionToPhoton::Enabled();
  if (m_m2p_enabled) {
    m_vsync.SetMotionToPhoton(&m_m2p);
  }

  // Build the compositor-protocol shells (xdg / agl / ivi / simple) in priority
  // order BEFORE registry enumeration so HandleGlobal can offer each
  // unclaimed global to them. The active shell is the first to bind (see
  // ActiveShell()). The selection ("auto" | "xdg" | "agl" | "ivi" | "simple")
  // comes from the first view's --shell / view.shell config; the Wayland
  // connection is shared, so one selection drives all views.
  const std::string shell_sel =
      configs.empty() ? std::string("auto")
                      : configs.front().view.shell.value_or("auto");
  // Whether any view wants a window type only the agl extension can serve.
  // Same question Display used to ask before the shell layer was unified, and
  // for the same reason: agl_shell admits one client at a time, so a view that
  // is content with plain xdg must not take it. Any view decides for all of
  // them -- the Wayland connection and its shells are shared.
  const bool wants_agl_extension =
      std::any_of(configs.begin(), configs.end(), [](const auto& cfg) {
        return WaylandWindow::get_window_type(cfg.view.window_type) !=
               WaylandWindow::WINDOW_NORMAL;
      });
  shells_ = ivi::WaylandShell::Create(shell_sel, wants_agl_extension);

  m_display = wl_display_connect(nullptr);
  if (m_display == nullptr) {
    ihs::log::critical("Failed to connect to Wayland display. {}",
                       strerror(errno));
    exit(-1);
  }

  // Own the registry as a wl::CRegistry so the text-input backend (which binds
  // through it) can share it; the per-global binds below stay raw via
  // reg.Get().
  if (!registry_.Create(m_display)) {
    ihs::log::critical("Failed to create Wayland registry.");
    exit(-1);
  }
  registry_.OnGlobal(
      [this](wl::CRegistry& reg, uint32_t name, std::string_view iface,
             uint32_t ver) { HandleGlobal(reg, name, iface, ver); });
  registry_.OnRemove([this](wl::CRegistry& /* reg */, const uint32_t name) {
    HandleGlobalRemove(name);
  });
  // First dispatch picks up registry globals (synchronous: the server emits
  // them immediately after we bind the registry). The roundtrip that follows
  // pulls in events the server emits ONLY in response to our binds — notably
  // wp_presentation.clock_id (now handled by the vsync provider).
  wl_display_dispatch(m_display);
  wl_display_roundtrip(m_display);

  // A text input for each seat bound so far; one that arrives later gets its
  // own as it is bound (HandleGlobal).
  for (const auto& si : m_all_seats) {
    BindTextInput(si.seat);
  }
  text_inputs_bound_ = true;

  // AGL's window-management facet maps output indices to wl_outputs owned here.
  for (auto& s : shells_) {
    s->SetOutputResolver([this](std::size_t i) -> wl_output* {
      return i < m_all_outputs.size() ? m_all_outputs[i]->output : nullptr;
    });
  }

  // Post-registry handshake (AGL roundtrips for agl_shell.bound_ok/bound_fail;
  // others are no-ops).
  for (auto& s : shells_) {
    if (!s->Sync(m_display)) {
      ihs::log::critical("[Display] shell '{}' handshake failed", s->Name());
      exit(EXIT_FAILURE);
    }
  }

  IHS_TRACE("- Display()");
}

void Display::NoteInput(const uint64_t ts_us) {
  if (!m_m2p_enabled) {
    return;
  }
  uint64_t ns = ts_us * 1000ULL;
  if (ts_us == 0) {
    // No high-resolution source: fall back to arrival time (same clock domain).
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    ns = static_cast<uint64_t>(t.tv_sec) * 1'000'000'000ULL +
         static_cast<uint64_t>(t.tv_nsec);
  }
  m_m2p.RecordInput(ns);
}

ivi::WaylandShell& Display::ActiveShell() const {
  for (const auto& s : shells_) {
    if (s->IsBound()) {
      return *s;
    }
  }
  ihs::log::critical(
      "[Display] no compositor shell bound (no xdg/agl/ivi/simple)");
  exit(EXIT_FAILURE);
}

Display::~Display() {
  IHS_TRACE("+ ~Display()");

  if (m_m2p_enabled) {
    m_m2p.LogSessionSummary("wayland");
    m_vsync.SetMotionToPhoton(nullptr);  // detach before m_m2p is destroyed
  }

  // Detach the async descriptors from the fds they were watching. App owns and
  // has already stopped the shared reactor; both fds are owned elsewhere (the
  // repeat timerfd by the keyboard handler, the display fd by libwayland), so
  // release() — never close() — them before the optionals are destroyed.
  ReleaseRepeatFd();
  ReleaseWaylandFd();
  // Tear down the text_input/manager proxies before the seats + display go
  // away.
  text_inputs_.Clear();
  // Send wl_keyboard teardown + free the handler's xkb objects/timerfd.
  keyboard_.Reset();
  // Destroy the zwp_input_timestamps_v1 subscriptions + manager while the
  // display connection is still alive.
  input_timestamps_.Reset();

  // The shells (xdg/agl/ivi/simple) own their protocol objects and tear them
  // down in their own destructors, invoked here while the connection is alive.
  shells_.clear();

  // Drain the vsync provider's in-flight wp_presentation_feedback proxies while
  // the connection is still up. ~WpFeedbackHandler calls wl_proxy_destroy(),
  // which walks the wl_display object map that wl_display_disconnect() (below)
  // frees. The m_vsync member destructor runs AFTER this body — i.e. after
  // disconnect — so leaving outstanding feedback for it to reap use-after-frees
  // whenever shutdown races an in-flight frame. Stop() is idempotent. See #287.
  m_vsync.Stop();

  if (m_shm)
    wl_shm_destroy(m_shm);

  if (m_subcompositor)
    wl_subcompositor_destroy(m_subcompositor);

  if (m_compositor)
    wl_compositor_destroy(m_compositor);

  if (m_cursor_theme)
    wl_cursor_theme_destroy(m_cursor_theme);

  if (m_cursor_surface)
    wl_surface_destroy(m_cursor_surface);

  // Destroy the registry before wl_display_disconnect: wl_registry_destroy
  // touches the display mutex inside libwayland.
  registry_.Reset();
  wl_display_flush(m_display);
  wl_display_disconnect(m_display);

  IHS_TRACE("- ~Display()");
}

void Display::HandleGlobal(wl::CRegistry& reg,
                           uint32_t name,
                           std::string_view iface,
                           uint32_t version) {
  auto* d = this;
  // The raw wl_registry* the per-global binds + the vsync/shells chain bind
  // through (they take the C handle; CRegistry owns it).
  wl_registry* registry = reg.Get();
  // C-string view for the strcmp-based comparisons retained below.
  const char* interface = iface.data();

  IHS_DEBUG("Wayland: {} version {}", iface, version);

  // Note when GPU-buffer-allocation protocols are advertised. Mesa's
  // Vulkan WSI Wayland implementation needs one of these to back the
  // swapchain; vkGetPhysicalDeviceSurfaceFormatsKHR returns
  // VK_ERROR_SURFACE_LOST_KHR when both are absent. The flags let the
  // backend pre-flight and emit a clear error rather than asserting.
  if (iface == "zwp_linux_dmabuf_v1") {
    d->m_has_linux_dmabuf = true;
    // Remember the global's name + advertised version so a Vulkan backend can
    // bind the v4 dma-buf feedback later (for the zero-copy present path),
    // independent of Mesa's WSI, which binds its own instance.
    d->m_linux_dmabuf_name = name;
    d->m_linux_dmabuf_version = version;
  } else if (iface == "wl_drm") {
    d->m_has_wl_drm = true;
  } else if (iface == "wp_linux_drm_syncobj_manager_v1") {
    // Remember the explicit-sync manager global so a Vulkan backend can bind it
    // for the wp_linux_drm_syncobj timeline path (acquire/release points that
    // replace the dma-buf present's CPU fence). Gated at runtime on this name.
    d->m_drm_syncobj_name = name;
    d->m_drm_syncobj_version = version;
  }

  if (iface == wl_compositor_interface.name) {
    if (version >= 3) {
      d->m_compositor = static_cast<wl_compositor*>(
          wl_registry_bind(registry, name, &wl_compositor_interface,
                           std::min(static_cast<uint32_t>(3), version)));
      IHS_DEBUG("\tBuffer Scale Enabled");
      d->m_buffer_scale_enable = true;
      if (d->m_shm) {
        d->m_cursor_surface = wl_compositor_create_surface(d->m_compositor);
      }
    } else {
      d->m_compositor = static_cast<wl_compositor*>(
          wl_registry_bind(registry, name, &wl_compositor_interface,
                           std::min(static_cast<uint32_t>(2), version)));
    }
    d->m_base_surface = wl_compositor_create_surface(d->m_compositor);
  } else if (iface == wl_subcompositor_interface.name) {
    d->m_subcompositor = static_cast<wl_subcompositor*>(
        wl_registry_bind(registry, name, &wl_subcompositor_interface,
                         std::min(static_cast<uint32_t>(1), version)));
  } else if (iface == wl_shm_interface.name) {
    d->m_shm = static_cast<wl_shm*>(
        wl_registry_bind(registry, name, &wl_shm_interface,
                         std::min(static_cast<uint32_t>(1), version)));
    wl_shm_add_listener(d->m_shm, &shm_listener, d);

    if (d->m_enable_cursor) {
      d->m_cursor_theme = wl_cursor_theme_load(d->m_cursor_theme_name.c_str(),
                                               kCursorSize, d->m_shm);
    }
    if (d->m_compositor) {
      d->m_cursor_surface = wl_compositor_create_surface(d->m_compositor);
    }
  } else if (iface == wl_output_interface.name) {
    const auto oi = std::make_shared<output_info_t>();
    std::fill_n(oi.get(), 1, output_info_t{});
    oi->global_id = name;
    oi->display = d;
    // be compat with v2 as well
#if defined(WL_OUTPUT_NAME_SINCE_VERSION) && \
    defined(WL_OUTPUT_DESCRIPTION_SINCE_VERSION)
    // Both events arrived in wl_output v4, so the two SINCE_VERSIONs are the
    // same number and testing them separately made the second comparison
    // unreachable -- always true wherever the first held. The max keeps the
    // requirement stated as "whichever of the two landed later" without
    // asserting they are equal, which is the part a future protocol bump
    // could change.
    constexpr auto kOutputNamedSince =
        std::max(static_cast<uint32_t>(WL_OUTPUT_NAME_SINCE_VERSION),
                 static_cast<uint32_t>(WL_OUTPUT_DESCRIPTION_SINCE_VERSION));
    if (version >= kOutputNamedSince)
      oi->output = static_cast<wl_output*>(
          wl_registry_bind(registry, name, &wl_output_interface,
                           std::min(static_cast<uint32_t>(4), version)));
    else
#endif
      oi->output = static_cast<wl_output*>(
          wl_registry_bind(registry, name, &wl_output_interface,
                           std::min(static_cast<uint32_t>(2), version)));
    wl_output_add_listener(oi->output, &output_listener, oi.get());
    IHS_DEBUG("Wayland: Output [{}]", d->m_all_outputs.size());
    d->m_all_outputs.push_back(oi);
  } else if (iface == wl_seat_interface.name) {
    const uint32_t seat_version = std::min(static_cast<uint32_t>(5), version);
    auto* seat = static_cast<wl_seat*>(
        wl_registry_bind(registry, name, &wl_seat_interface, seat_version));
    d->m_all_seats.push_back({name, seat_version, seat});
    IHS_DEBUG("Wayland: Seat [{}]", d->m_all_seats.size());
    wl_seat_add_listener(seat, &seat_listener, d);
    // Seats there at startup get theirs after the roundtrip.
    if (d->text_inputs_bound_) {
      d->BindTextInput(seat);
    }
  } else if (iface ==
             viewporter::client::wp_viewporter_traits::interface_name) {
    d->m_viewporter = static_cast<wl_proxy*>(wl_registry_bind(
        registry, name, &viewporter::client::wp_viewporter_traits::wl_iface(),
        std::min(viewporter::client::wp_viewporter_traits::version, version)));
  } else if (iface ==
             fractional_scale_v1::client::
                 wp_fractional_scale_manager_v1_traits::interface_name) {
    d->m_fractional_scale_manager = static_cast<wl_proxy*>(wl_registry_bind(
        registry, name,
        &fractional_scale_v1::client::wp_fractional_scale_manager_v1_traits::
            wl_iface(),
        std::min(fractional_scale_v1::client::
                     wp_fractional_scale_manager_v1_traits::version,
                 version)));
  }
  // zwp_text_input_manager_v3 — recorded for each seat's text input, made
  // after the startup roundtrip. If the compositor never advertises it, there
  // are none and all IME paths no-op.
  else if (iface == "zwp_text_input_manager_v3") {
    d->text_input_manager_name_ = name;
    d->text_input_manager_version_ = version;
  }
  // wp_presentation is owned by the vsync provider;
  // zwp_input_timestamps_manager_v1 by the input-timestamps provider (which
  // subscribes any devices the seat has already announced). Short-circuit ||:
  // each global is offered to at most one owner.
  else if (d->m_vsync.TryBindGlobal(registry, name, interface, version) ||
           d->input_timestamps_.TryBindGlobal(registry, name, interface,
                                              version)) {
    // Claimed by whichever provider returned true; the bind happened in the
    // condition and there is nothing left for this branch to do.
  }
  // Everything else: offer the global to each compositor-protocol shell
  // (xdg/agl/ivi/simple); the first that claims it wins.
  else {
    for (auto& s : d->shells_) {
      if (s->TryBindGlobal(registry, name, interface, version)) {
        break;
      }
    }
  }
}

void Display::display_handle_geometry(void* data,
                                      struct wl_output* /* wl_output */,
                                      int /* x */,
                                      int /* y */,
                                      int physical_width,
                                      int physical_height,
                                      int /* subpixel */,
                                      const char* /* make */,
                                      const char* /* model */,
                                      int transform) {
  auto* oi = static_cast<output_info_t*>(data);
  oi->physical_width = static_cast<unsigned int>(physical_width);
  oi->physical_height = static_cast<unsigned int>(physical_height);
  oi->transform = transform;

  IHS_DEBUG("Physical width: {} mm x {} mm", physical_width, physical_height);
}

void Display::display_handle_mode(void* data,
                                  struct wl_output* /* wl_output */,
                                  uint32_t flags,
                                  int width,
                                  int height,
                                  int refresh) {
  auto* oi = static_cast<output_info_t*>(data);

  if ((flags & WL_OUTPUT_MODE_CURRENT) == WL_OUTPUT_MODE_CURRENT) {
    oi->height = static_cast<unsigned int>(height);
    oi->width = static_cast<unsigned int>(width);
    oi->refresh_rate = refresh / 1000.0;
    if (oi->display) {
      oi->display->NotifyOutputResized(oi);
    }
  }

  IHS_DEBUG("Video mode: {} x {} @ {} Hz", width, height, refresh / 1000.0);
}

void Display::display_handle_scale(void* data,
                                   struct wl_output* /* wl_output */,
                                   int32_t factor) {
  auto* oi = static_cast<output_info_t*>(data);
  oi->scale = factor;

  IHS_DEBUG("Display Scale Factor: {}", factor);
}

void Display::display_handle_done(void* data,
                                  struct wl_output* /* wl_output */) {
  auto* oi = static_cast<output_info_t*>(data);
  oi->done = true;
  oi->display->NotifyOutputScaleChanged(oi);
  oi->display->EmitOutputDone(oi);
}

void Display::display_handle_name(void* data,
                                  struct wl_output* /* wl_output */,
                                  const char* name) {
  auto* oi = static_cast<output_info_t*>(data);
  oi->name = std::string(name);
}

void Display::display_handle_desc(void* data,
                                  struct wl_output* /* wl_output */,
                                  const char* desc) {
  auto* oi = static_cast<output_info_t*>(data);
  oi->desc = std::string(desc);
}

const wl_output_listener Display::output_listener = {display_handle_geometry,
                                                     display_handle_mode,
                                                     display_handle_done,
                                                     display_handle_scale
#if defined(WL_OUTPUT_NAME_SINCE_VERSION) && \
    defined(WL_OUTPUT_DESCRIPTION_SINCE_VERSION)
                                                     ,
                                                     display_handle_name,
                                                     display_handle_desc
#endif
};

void Display::shm_format(void* /* data */,
                         struct wl_shm* /* wl_shm */,
                         uint32_t /* format */) {}

const wl_shm_listener Display::shm_listener = {shm_format};

void Display::seat_handle_capabilities(void* data,
                                       struct wl_seat* seat,
                                       uint32_t caps) {
  auto* d = static_cast<Display*>(data);
  for (auto& si : d->m_all_seats) {
    if (si.seat == seat) {
      si.caps = caps;
    }
  }

  // Drop what this seat held and no longer offers.
  if (!(caps & WL_SEAT_CAPABILITY_POINTER) && d->m_pointer_seat == seat) {
    d->ReleasePointer();
  }
  if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && d->m_keyboard_seat == seat) {
    d->ReleaseKeyboard();
  }
  if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && d->m_touch_seat == seat) {
    d->ReleaseTouch();
  }
  // Take what nothing holds, from this seat or, for what it just dropped,
  // another that has it.
  d->AdoptSeatInputs();
}

void Display::seat_handle_name(void* /* data */,
                               struct wl_seat* /* seat */,
                               const char* name) {
  (void)name;
  IHS_DEBUG("Seat: {}", name);
}

const wl_seat_listener Display::seat_listener = {
    .capabilities = seat_handle_capabilities,
    .name = seat_handle_name,
};

bool Display::pointerButtonStatePressed(struct pointer const* p) {
  return p->down;
}

namespace {

uint32_t FlutterButtonFor(const uint32_t button) {
  switch (button) {
    case BTN_LEFT:
      return kFlutterPointerButtonMousePrimary;
    case BTN_MIDDLE:
      return kFlutterPointerButtonMouseMiddle;
    case BTN_RIGHT:
      return kFlutterPointerButtonMouseSecondary;
    case BTN_SIDE:
      return kFlutterPointerButtonMouseBack;
    case BTN_EXTRA:
      return kFlutterPointerButtonMouseForward;
    default:
      return 0;
  }
}

}  // namespace

void Display::pointer_handle_enter(void* data,
                                   struct wl_pointer* /* pointer */,
                                   uint32_t serial,
                                   struct wl_surface* surface,
                                   wl_fixed_t sx,
                                   wl_fixed_t sy) {
  auto* d = static_cast<Display*>(data);
  const SurfaceTarget target = d->TargetFor(surface);
  d->m_active_surface = surface;
  d->m_active_engine = target.engine;
  d->m_active_view_id = target.view_id;

  d->m_pointer.event.surface_x = wl_fixed_to_double(sx);
  d->m_pointer.event.surface_y = wl_fixed_to_double(sy);
  d->m_pointer.serial = serial;
  d->m_pointer.inside = true;
  // Buttons already held belong to a press the engine never saw.
  d->m_pointer.buttons = 0;
  d->m_pointer.down = false;

  // The cursor image is undefined on enter until the client sets it with this
  // enter's serial, so a shape set once survives only until the pointer leaves
  // the surface. Re-assert it here, before the engine hears about the enter:
  // the application should not have to re-send a cursor it has not changed.
  d->RestoreCursor();

  if (d->m_active_engine) {
    d->m_active_engine->CoalesceMouseEvent(
        kFlutterPointerSignalKindNone, kAdd, d->m_pointer.event.surface_x,
        d->m_pointer.event.surface_y, 0.0, 0.0, 0, 0, d->m_active_view_id);
  }
}

void Display::pointer_handle_leave(void* data,
                                   struct wl_pointer* /* pointer */,
                                   uint32_t serial,
                                   struct wl_surface* /* surface */) {
  auto* d = static_cast<Display*>(data);

  d->m_pointer.serial = serial;
  d->m_pointer.inside = false;

  // A remove while down is taken by the engine as a cancel of the gesture.
  if (d->m_active_engine) {
    d->m_active_engine->CoalesceMouseEvent(kFlutterPointerSignalKindNone,
                                           kRemove, 0.0, 0.0, 0.0, 0.0, 0, 0,
                                           d->m_active_view_id);
  }
  d->m_pointer.buttons = 0;
  d->m_pointer.down = false;
}

void Display::pointer_handle_motion(void* data,
                                    struct wl_pointer* /* pointer */,
                                    uint32_t /* time */,
                                    wl_fixed_t sx,
                                    wl_fixed_t sy) {
  auto* d = static_cast<Display*>(data);
  // Take BEFORE the mask gate: motion carries a wl timestamp, so a
  // zwp_input_timestamps_v1 stamp may be pending for it. Consuming it even
  // when the event is dropped keeps a stale stamp from attaching to a later
  // event.
  const uint64_t ts_us = d->input_timestamps_.TakePointerTimeUs();
  d->NoteInput(ts_us);

  if (!d->m_wayland_event_mask.pointer_motion) {
    d->m_pointer.event.surface_x = wl_fixed_to_double(sx);
    d->m_pointer.event.surface_y = wl_fixed_to_double(sy);

    if (d->m_active_engine) {
      const FlutterPointerPhase phase =
          pointerButtonStatePressed(&d->m_pointer) ? kMove : kHover;
      d->m_active_engine->CoalesceMouseEvent(
          kFlutterPointerSignalKindNone, phase, d->m_pointer.event.surface_x,
          d->m_pointer.event.surface_y, 0.0, 0.0, d->m_pointer.buttons, ts_us,
          d->m_active_view_id);
    }
  }
}

void Display::pointer_handle_button(void* data,
                                    struct wl_pointer* /* wl_pointer */,
                                    uint32_t serial,
                                    uint32_t /* time */,
                                    uint32_t button,
                                    uint32_t state) {
  auto* d = static_cast<Display*>(data);
  // Take before the mask gate (see pointer_handle_motion).
  const uint64_t ts_us = d->input_timestamps_.TakePointerTimeUs();
  d->NoteInput(ts_us);
  if (!d->m_wayland_event_mask.pointer_buttons) {
    d->m_pointer.event.button = button;
    d->m_pointer.event.state = state;
    d->m_pointer.serial = serial;

    // The engine wants down, then moves, then up, with a change of buttons
    // while down sent as a move. A release whose press it never saw is
    // dropped.
    const uint32_t bit = FlutterButtonFor(button);
    if (bit == 0) {
      return;
    }
    FlutterPointerPhase phase{};
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
      d->m_pointer.buttons |= bit;
      phase = d->m_pointer.down ? kMove : kDown;
      d->m_pointer.down = true;
    } else {
      if ((d->m_pointer.buttons & bit) == 0) {
        return;
      }
      d->m_pointer.buttons &= ~bit;
      phase = d->m_pointer.buttons != 0 ? kMove : kUp;
      d->m_pointer.down = d->m_pointer.buttons != 0;
    }

    if (d->m_active_engine) {
      d->m_active_engine->CoalesceMouseEvent(
          kFlutterPointerSignalKindNone, phase, d->m_pointer.event.surface_x,
          d->m_pointer.event.surface_y, 0.0, 0.0, d->m_pointer.buttons, ts_us,
          d->m_active_view_id);
    }
  }
}

void Display::pointer_handle_axis(void* data,
                                  struct wl_pointer* /* wl_pointer */,
                                  uint32_t time,
                                  uint32_t axis,
                                  wl_fixed_t value) {
  auto* d = static_cast<Display*>(data);
  // Take before the mask gate (see pointer_handle_motion).
  const uint64_t ts_us = d->input_timestamps_.TakePointerTimeUs();
  d->NoteInput(ts_us);
  if (!d->m_wayland_event_mask.pointer_axis) {
    d->m_pointer.event.time = time;
    d->m_pointer.event.axes[axis].value = wl_fixed_to_double(value);

    if (d->m_active_engine) {
      d->m_active_engine->CoalesceMouseEvent(
          kFlutterPointerSignalKindScroll, d->m_pointer.down ? kMove : kHover,
          d->m_pointer.event.surface_x, d->m_pointer.event.surface_y,
          d->m_pointer.event.axes[1].value, d->m_pointer.event.axes[0].value,
          d->m_pointer.buttons, ts_us, d->m_active_view_id);
    }
  }
}

void Display::pointer_handle_frame(void* /* data */,
                                   struct wl_pointer* /* wl_pointer */) {}

void Display::pointer_handle_axis_source(void* /* data */,
                                         struct wl_pointer* /* wl_pointer */,
                                         uint32_t /* axis_source */) {}

void Display::pointer_handle_axis_stop(void* data,
                                       struct wl_pointer* /* wl_pointer */,
                                       uint32_t /* time */,
                                       uint32_t /* axis */) {
  // axis_stop carries a wl timestamp, so a high-resolution stamp may be
  // pending for it even though the event itself is not forwarded; discard it
  // so it can't attach to the next motion/button/axis.
  (void)static_cast<Display*>(data)->input_timestamps_.TakePointerTimeUs();
}

void Display::pointer_handle_axis_discrete(void* /* data */,
                                           struct wl_pointer* /* wl_pointer */,
                                           uint32_t /* axis */,
                                           int32_t /* discrete */) {}

const wl_pointer_listener Display::pointer_listener = {
    .enter = pointer_handle_enter,
    .leave = pointer_handle_leave,
    .motion = pointer_handle_motion,
    .button = pointer_handle_button,
    .axis = pointer_handle_axis,
    .frame = pointer_handle_frame,
    .axis_source = pointer_handle_axis_source,
    .axis_stop = pointer_handle_axis_stop,
    .axis_discrete = pointer_handle_axis_discrete,
#if defined(WL_POINTER_AXIS_VALUE120_SINCE_VERSION)
    .axis_value120 = nullptr,
#endif
#if defined(WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION)
    .axis_relative_direction = nullptr,
#endif
};

void Display::OnKey(const wl::KeyEvent& ev) {
  // Runs on the reactor thread for both real key events and repeat ticks. The
  // handler already resolved keysym + effective modifiers from its xkb_state;
  // mirror the old keyboard_handle_key dispatch exactly (evdev → XKB scancode
  // is ev.key + 8). KeyCallback re-posts onto the engine strand.
  if (!m_view_controller_state) {
    return;
  }
  KeyCallback(m_view_controller_state,
              ev.state == WL_KEYBOARD_KEY_STATE_RELEASED, ev.keysym,
              ev.key + 8u, ev.modifiers);
}

void Display::OnKeymap(xkb_keymap* keymap) {
  // The handler owns the compiled keymap/xkb_state; we only forward a ref to
  // the engine. Post KeymapChangedCallback onto the platform strand so the
  // TextInputPlugin state mutation is serialized with the key-event callbacks;
  // ref the keymap so it outlives the post.
  if (!m_view_controller_state || !keymap) {
    return;
  }
  auto* vcs = m_view_controller_state;
  if (vcs->engine && vcs->engine->GetPlatformTaskRunner()) {
    xkb_keymap_ref(keymap);
    asio::post(*vcs->engine->GetPlatformTaskRunner()->GetStrandContext(),
               [vcs, keymap]() {
                 KeymapChangedCallback(vcs, keymap);
                 xkb_keymap_unref(keymap);
               });
  }
}

void Display::FocusKeyboard::OnEnter(const uint32_t serial,
                                     wl_proxy* surface,
                                     wl_array* keys) {
  wl::KeyboardHandler<Display>::OnEnter(serial, surface, keys);
  if (app_ != nullptr) {
    app_->OnKeyboardFocus(reinterpret_cast<wl_surface*>(surface));
  }
}

void Display::FocusKeyboard::OnLeave(const uint32_t serial, wl_proxy* surface) {
  if (app_ != nullptr) {
    app_->OnKeyboardFocus(nullptr);
  }
  wl::KeyboardHandler<Display>::OnLeave(serial, surface);
}

void Display::OnKeyboardFocus(wl_surface* surface) {
  const SurfaceTarget target =
      surface != nullptr ? TargetFor(surface) : SurfaceTarget{};
  const bool same = target.engine == m_kb_target.engine &&
                    target.view_id == m_kb_target.view_id;
  if (m_kb_target.engine != nullptr && !same) {
    m_kb_target.engine->SendViewFocus(m_kb_target.view_id, false);
  }
  m_kb_surface = surface;
  m_kb_target = target;
  if (target.engine == nullptr) {
    text_inputs_.SetFocusView(std::nullopt);
    return;
  }
  if (!same) {
    target.engine->SendViewFocus(target.view_id, true);
  }
  text_inputs_.SetFocusView(TextInputSeats<wl::ime::SelectedTextInput>::View{
      target.engine, target.view_id});
}

void Display::OnKeyboardLeave() {
  // Keyboard focus left the surface. Post FocusLostCallback onto the platform
  // strand so the TextInputPlugin preedit reset is serialized with the
  // key-event callbacks. (wl::KeyboardHandler already stopped key-repeat.)
  if (!m_view_controller_state) {
    return;
  }
  auto* vcs = m_view_controller_state;
  if (vcs->engine && vcs->engine->GetPlatformTaskRunner()) {
    asio::post(*vcs->engine->GetPlatformTaskRunner()->GetStrandContext(),
               [vcs]() { FocusLostCallback(vcs); });
  }
}

// ── wl::ime::TextInputListener — compositor IME events (reactor thread)
// ───────
//
// Each callback posts onto the engine platform strand and drives the
// TextInputPlugin, mirroring OnKeyboardLeave so IME edits serialize with the
// key-event path. The plugin is owned by the view-controller state and only
// touched on that strand.

void Display::OnEnter() {
  // A seat's text input entered. The backend has made its enable pending, and
  // enable resets the content type, cursor rectangle and surrounding text, so
  // they go again with the commit that applies it. Nothing else would send
  // them: the engine only calls on a change of its own, which focus moving
  // between surfaces or seats is not.
  text_inputs_.OnEnter();
}

void Display::OnLeave() {
  // The field lost IME focus. Clear any in-progress preedit so a stale
  // composing run doesn't linger; post onto the engine strand.
  if (!m_view_controller_state) {
    return;
  }
  auto* vcs = m_view_controller_state;
  if (vcs->engine && vcs->engine->GetPlatformTaskRunner() &&
      vcs->text_input_plugin) {
    auto* plugin = vcs->text_input_plugin.get();
    asio::post(*vcs->engine->GetPlatformTaskRunner()->GetStrandContext(),
               [plugin]() { plugin->SetPreeditString(std::string{}, 0, 0); });
  }
}

void Display::OnCommitString(std::string_view utf8) {
  if (!m_view_controller_state) {
    return;
  }
  auto* vcs = m_view_controller_state;
  if (vcs->engine && vcs->engine->GetPlatformTaskRunner() &&
      vcs->text_input_plugin) {
    auto* plugin = vcs->text_input_plugin.get();
    std::string text(utf8);
    asio::post(
        *vcs->engine->GetPlatformTaskRunner()->GetStrandContext(),
        [plugin, text = std::move(text)]() { plugin->CommitString(text); });
  }
}

void Display::OnPreeditString(std::string_view utf8,
                              int32_t cursor_begin,
                              int32_t cursor_end) {
  if (!m_view_controller_state) {
    return;
  }
  auto* vcs = m_view_controller_state;
  if (vcs->engine && vcs->engine->GetPlatformTaskRunner() &&
      vcs->text_input_plugin) {
    auto* plugin = vcs->text_input_plugin.get();
    std::string text(utf8);
    asio::post(*vcs->engine->GetPlatformTaskRunner()->GetStrandContext(),
               [plugin, text = std::move(text), cursor_begin, cursor_end]() {
                 plugin->SetPreeditString(text, cursor_begin, cursor_end);
               });
  }
}

void Display::OnDeleteSurroundingText(uint32_t before_bytes,
                                      uint32_t after_bytes) {
  if (!m_view_controller_state) {
    return;
  }
  auto* vcs = m_view_controller_state;
  if (vcs->engine && vcs->engine->GetPlatformTaskRunner() &&
      vcs->text_input_plugin) {
    auto* plugin = vcs->text_input_plugin.get();
    asio::post(*vcs->engine->GetPlatformTaskRunner()->GetStrandContext(),
               [plugin, before_bytes, after_bytes]() {
                 plugin->DeleteSurrounding(static_cast<int>(before_bytes),
                                           static_cast<int>(after_bytes));
               });
  }
}

// ── Text-input drivers (engine strand -> reactor thread) ─────────────────────
//
// Posted onto the reactor io_context so the text_input proxies are only mutated
// on the reactor thread. All are graceful no-ops while there are none.

void Display::ActivateTextInput(uint32_t hint,
                                uint32_t purpose,
                                int32_t x,
                                int32_t y,
                                int32_t width,
                                int32_t height,
                                const Engine* engine,
                                const int64_t view_id) {
  if (!ioc_) {
    return;
  }
  asio::post(
      *ioc_, [this, hint, purpose, x, y, width, height, engine, view_id]() {
        text_inputs_.Activate(
            static_cast<wl::ime::ContentHint>(hint),
            static_cast<wl::ime::ContentPurpose>(purpose), x, y, width, height,
            TextInputSeats<wl::ime::SelectedTextInput>::View{engine, view_id});
      });
}

void Display::DeactivateTextInput() {
  if (!ioc_) {
    return;
  }
  asio::post(*ioc_, [this]() { text_inputs_.Deactivate(); });
}

void Display::UpdateTextInputCursorRect(int32_t x,
                                        int32_t y,
                                        int32_t width,
                                        int32_t height,
                                        const Engine* engine,
                                        const int64_t view_id) {
  if (!ioc_) {
    return;
  }
  asio::post(*ioc_, [this, x, y, width, height, engine, view_id]() {
    text_inputs_.SetCursorRectangle(
        x, y, width, height,
        TextInputSeats<wl::ime::SelectedTextInput>::View{engine, view_id});
  });
}

void Display::UpdateTextInputSurrounding(const std::string& utf8,
                                         uint32_t cursor,
                                         uint32_t anchor) {
  if (!ioc_) {
    return;
  }
  asio::post(*ioc_, [this, utf8, cursor, anchor]() {
    text_inputs_.SetSurroundingText(utf8, cursor, anchor);
  });
}

// All wl_touch handlers run on the wayland event thread, so m_touch needs no
// locking. down/up/motion only accumulate into m_touch.frame; the batch is
// handed to the engine on wl_touch.frame — the protocol's atomicity boundary
// (everything between two frame events is one logically-simultaneous hardware
// scan). A 10-finger update therefore reaches the engine as one group (one
// lock, one main-loop wake, one FlutterEngineSendPointerEvent call → one
// UI-thread task in the engine) instead of ten independent submissions that
// can be split across flushes mid-scan.

void Display::touch_handle_down(void* data,
                                struct wl_touch* /* wl_touch */,
                                uint32_t /* serial */,
                                uint32_t /* time */,
                                struct wl_surface* surface,
                                int32_t id,
                                wl_fixed_t x_w,
                                wl_fixed_t y_w) {
  auto* d = static_cast<Display*>(data);
  // Take FIRST: the pending high-res stamp belongs to this event, not to the
  // frame a possible engine-switch flush below sends out.
  const uint64_t ts_us = d->input_timestamps_.TakeTouchTimeUs();

  // Contacts must not straddle engines, or views of one engine, within one
  // batch: if a new contact lands on a surface that is another engine's or
  // another view's, flush what belongs to the previous one first.
  const SurfaceTarget target = d->TargetFor(surface);
  if (target.engine != d->m_touch_engine ||
      target.view_id != d->m_touch_view_id) {
    d->m_touch_frame.Flush();
  }
  d->m_active_surface = surface;
  d->m_touch_engine = target.engine;
  d->m_touch_view_id = target.view_id;

  d->m_touch_frame.Down(id, wl_fixed_to_double(x_w), wl_fixed_to_double(y_w),
                        ts_us);
}

void Display::touch_handle_up(void* data,
                              struct wl_touch* /* wl_touch */,
                              uint32_t /* serial */,
                              uint32_t /* time */,
                              int32_t id) {
  auto* d = static_cast<Display*>(data);
  // Take before the unknown-id early return: up carries a wl timestamp, so a
  // pending stamp must be consumed even for dropped events.
  const uint64_t ts_us = d->input_timestamps_.TakeTouchTimeUs();

  // No flush here. #714 flushed on up to cover weston <= 11 dropping the
  // post-up frame, which split every multi-contact scan; the dispatch-round
  // flush in PollEvents / ArmWaylandRead covers that compositor instead. See
  // touch_frame.h.
  d->m_touch_frame.Up(id, ts_us);
}

void Display::touch_handle_motion(void* data,
                                  struct wl_touch* /* wl_touch */,
                                  uint32_t /* time */,
                                  int32_t id,
                                  wl_fixed_t x_w,
                                  wl_fixed_t y_w) {
  auto* d = static_cast<Display*>(data);
  // Take before the unknown-id early return (see touch_handle_up).
  const uint64_t ts_us = d->input_timestamps_.TakeTouchTimeUs();
  d->m_touch_frame.Motion(id, wl_fixed_to_double(x_w), wl_fixed_to_double(y_w),
                          ts_us);
}

void Display::touch_handle_cancel(void* data, struct wl_touch* /* wl_touch */) {
  auto* d = static_cast<Display*>(data);
  IHS_DEBUG("touch_handle_cancel");
  // Every active contact must be canceled in the engine, not just device 0: a
  // contact left in the down phase trips FML_DCHECK(!state.is_down) in the
  // engine's PointerDataPacketConverter on the next session's down for that
  // device, and leaks its gesture-arena entry in the framework.
  d->m_touch_frame.Cancel();
}

void Display::touch_handle_frame(void* data, struct wl_touch* /* wl_touch */) {
  static_cast<Display*>(data)->m_touch_frame.Frame();
}

void Display::DeliverTouchFrame(const ihs::TouchEvent* events,
                                const std::size_t count,
                                const uint64_t frame_time_us) {
  if (m_touch_engine == nullptr) {
    return;
  }
  IHS_TRACE("[touch] scan: {} contact update(s), stamp {}", count,
            frame_time_us);
  // One motion-to-photon sample per scan, not one per contact.
  NoteInput(frame_time_us);
  m_touch_engine->CoalesceTouchFrame(events, count, frame_time_us,
                                     m_touch_view_id);
}

constexpr wl_touch_listener Display::touch_listener = {
    .down = touch_handle_down,
    .up = touch_handle_up,
    .motion = touch_handle_motion,
    .frame = touch_handle_frame,
    .cancel = touch_handle_cancel,
#if defined(WL_TOUCH_SHAPE_SINCE_VERSION)
    .shape = nullptr,
#endif
#if defined(WL_TOUCH_ORIENTATION_SINCE_VERSION)
    .orientation = nullptr,
#endif
};

int Display::PollEvents() {
  while (wl_display_prepare_read(m_display) != 0) {
    wl_display_dispatch_pending(m_display);
  }
  wl_display_flush(m_display);

  wl_display_read_events(m_display);
  const int n = wl_display_dispatch_pending(m_display);
  // The round drained, so every event of the current touch scan has been
  // delivered. Flush a scan whose wl_touch.frame never came -- weston <= 11
  // drops the one after an up. Free when a frame did arrive: the accumulator is
  // already empty. This is what replaced #714's flush-on-up, which split every
  // multi-contact scan; see wayland/touch_frame.h.
  m_touch_frame.EndOfDispatch();
  return n;
}

void Display::ArmWaylandRead() {
  // Canonical libwayland + reactor integration: prepare a read on the calling
  // (reactor) thread, flush outbound requests, then wait for the display fd to
  // become readable. The handler reads + dispatches and re-arms itself, so the
  // io_context never returns from run() until the descriptor is canceled.
  while (wl_display_prepare_read(m_display) != 0) {
    wl_display_dispatch_pending(m_display);
  }
  read_armed_ = true;
  wl_display_flush(m_display);

  wl_fd_->async_wait(asio::posix::stream_descriptor::wait_read,
                     [this](const std::error_code& ec) {
                       const bool was_armed = read_armed_;
                       read_armed_ = false;
                       if (ec) {
                         // Canceled (teardown) — undo the pending
                         // prepare_read, unless ReleaseWaylandFd already did.
                         // Only one of the two may: libwayland counts readers,
                         // and canceling twice would drop the count below what
                         // is outstanding.
                         if (was_armed) {
                           wl_display_cancel_read(m_display);
                         }
                         return;
                       }
                       wl_display_read_events(m_display);
                       wl_display_dispatch_pending(m_display);
                       // See PollEvents: close out a touch scan whose frame
                       // the compositor never sent.
                       m_touch_frame.EndOfDispatch();
                       ArmWaylandRead();
                     });
}

bool Display::PostToEventLoop(std::function<void()> fn) const {
  if (ioc_ == nullptr) {
    return false;
  }
  asio::post(*ioc_, std::move(fn));
  return true;
}

void Display::WithoutPendingRead(const std::function<void()>& fn) {
  const bool armed = read_armed_;
  if (armed) {
    read_armed_ = false;
    wl_display_cancel_read(m_display);
  }
  fn();
  if (armed) {
    while (wl_display_prepare_read(m_display) != 0) {
      wl_display_dispatch_pending(m_display);
    }
    read_armed_ = true;
    wl_display_flush(m_display);
  }
}

void Display::ArmRepeatFd() {
  // ioc_ is wired by App after construction; the constructor's seat enumeration
  // can create the keyboard before then, so defer arming until StartEvents.
  if (!ioc_ || keyboard_.IsNull()) {
    return;
  }
  const int fd = keyboard_.Get()->GetRepeatFd();
  if (fd < 0) {
    return;
  }
  // The timerfd is owned by the keyboard handler; the descriptor must not close
  // it (released in ReleaseRepeatFd). Registered on the App-owned reactor.
  repeat_fd_.emplace(*ioc_, fd);
  ArmRepeatWait();
}

void Display::ArmRepeatWait() {
  repeat_fd_->async_wait(asio::posix::stream_descriptor::wait_read,
                         [this](const std::error_code& ec) {
                           if (ec) {
                             return;
                           }
                           // Re-resolves keysym/modifiers from the handler's
                           // xkb_state on this (reactor) thread, then re-arms.
                           if (!keyboard_.IsNull()) {
                             keyboard_.Get()->DispatchRepeat();
                           }
                           ArmRepeatWait();
                         });
}

void Display::ReleaseRepeatFd() {
  if (!repeat_fd_) {
    return;
  }
  std::error_code ec;
  repeat_fd_->cancel(ec);
  repeat_fd_->release();  // detach without closing the handler's timerfd
  repeat_fd_.reset();
}

void Display::ReleaseWaylandFd() {
  if (!wl_fd_) {
    return;
  }
  std::error_code ec;
  wl_fd_->cancel(ec);
  wl_fd_->release();  // detach without closing libwayland's display fd
  wl_fd_.reset();
  // cancel() only queues the handler with operation_aborted, and the reactor
  // has already been stopped by the time this runs — so the cancel_read in
  // ArmWaylandRead's handler never executes and the prepare_read it left
  // outstanding would stay outstanding for the life of the process. libwayland
  // then blocks any other thread that tries to read: wl_display_read_events
  // waits for a reader that will never read. Mesa's Wayland WSI does exactly
  // that inside vkDestroySwapchainKHR (wl_display_roundtrip_queue), which runs
  // later in this same teardown, so leaving it armed hangs the process on exit
  // instead of letting it quit.
  if (read_armed_) {
    read_armed_ = false;
    wl_display_cancel_read(m_display);
  }
}

void Display::StartEvents() {
  if (wl_fd_) {
    return;  // already armed
  }
  // App must have wired the shared reactor first.
  assert(ioc_ && "Display::SetEventLoop must precede StartEvents");
  // Registry/seat enumeration already ran (synchronously) in the constructor;
  // arm the display fd on the App-owned reactor. Construct the descriptor over
  // the wl fd (libwayland owns it; released in ~Display / StopEvents).
  wl_fd_.emplace(*ioc_, wl_display_get_fd(m_display));
  ArmWaylandRead();
  // A keyboard bound during the constructor's seat enumeration deferred its
  // repeat-fd arming (no reactor yet); arm it now that ioc_ is wired.
  if (!keyboard_.IsNull()) {
    ArmRepeatFd();
  }
}

void Display::StopEvents() {
  // App owns and stops the reactor; this connection only detaches its own
  // descriptors from the (libwayland / handler) fds. Called from ~App after the
  // reactor has stopped, so no concurrent reactor access — cancel + release
  // directly (release() never closes the borrowed fds).
  ReleaseRepeatFd();
  ReleaseWaylandFd();
}

void Display::SetEngine(wl_surface* surface,
                        Engine* engine,
                        const int64_t view_id) {
  m_surface_engine_map[surface] = SurfaceTarget{engine, view_id};
  // Keyboard focus may have entered the surface before it was routed here;
  // its view hears of it now.
  if (ioc_) {
    asio::post(*ioc_, [this, surface]() {
      if (m_kb_surface == surface && m_kb_target.engine == nullptr) {
        OnKeyboardFocus(surface);
      }
    });
  }
  // An added view's surface is only a route; the engine's own surface stays
  // the default target until the pointer says otherwise.
  if (view_id == 0) {
    m_active_engine = engine;
    m_active_surface = surface;
    m_active_view_id = 0;
  }
}

void Display::ForgetSurface(wl_surface* surface) {
  const auto it = m_surface_engine_map.find(surface);
  if (it == m_surface_engine_map.end()) {
    return;
  }
  const int64_t view_id = it->second.view_id;
  m_surface_engine_map.erase(it);
  // Input still aimed at the surface goes to view 0 until the compositor
  // names the next one: the view behind it is gone from the engine.
  if (m_active_surface == surface) {
    m_active_surface = nullptr;
  }
  // The view is gone from the engine; no focus event for it.
  if (m_kb_surface == surface) {
    m_kb_surface = nullptr;
    m_kb_target = {};
  }
  if (view_id != 0 && m_active_view_id == view_id) {
    m_active_view_id = 0;
  }
  // A touch sequence that began there is dropped, not handed to view 0
  // without its down; the next down picks its own target.
  if (view_id != 0 && m_touch_view_id == view_id) {
    m_touch_engine = nullptr;
    m_touch_view_id = 0;
  }
}

Display::SurfaceTarget Display::TargetFor(wl_surface* surface) const {
  if (const auto it = m_surface_engine_map.find(surface);
      it != m_surface_engine_map.end()) {
    return it->second;
  }
  return {};
}

void Display::RegisterWindow(WaylandWindow* window) {
  if (!window) {
    return;
  }
  std::lock_guard lock(m_windows_lock);
  m_windows.push_back(window);
}

void Display::UnregisterWindow(WaylandWindow* window) {
  std::lock_guard lock(m_windows_lock);
  m_windows.erase(std::remove(m_windows.begin(), m_windows.end(), window),
                  m_windows.end());
}

size_t Display::IndexOfOutput(const output_info_t* oi) const {
  for (size_t i = 0; i < m_all_outputs.size(); ++i) {
    if (m_all_outputs[i].get() == oi) {
      return i;
    }
  }
  return m_all_outputs.size();
}

void Display::NotifyOutputScaleChanged(const output_info_t* oi) {
  const size_t idx = IndexOfOutput(oi);
  if (idx >= m_all_outputs.size()) {
    return;
  }
  const int32_t scale = GetBufferScale(static_cast<uint32_t>(idx));
  std::vector<WaylandWindow*> snapshot;
  {
    std::lock_guard lock(m_windows_lock);
    snapshot = m_windows;
  }
  for (auto* w : snapshot) {
    w->OnOutputScaleChanged(idx, scale);
  }
}

wl_proxy* Display::CreateViewport(struct wl_surface* surface) const {
  namespace vp = viewporter::client;
  if (m_viewporter == nullptr || surface == nullptr) {
    return nullptr;
  }
  return wl_proxy_marshal_constructor(
      m_viewporter, vp::wp_viewporter_traits::Op::GetViewport,
      &vp::wp_viewport_traits::wl_iface(), nullptr, surface);
}

wl_proxy* Display::CreateFractionalScale(struct wl_surface* surface) const {
  namespace fs = fractional_scale_v1::client;
  if (m_fractional_scale_manager == nullptr || surface == nullptr) {
    return nullptr;
  }
  return wl_proxy_marshal_constructor(
      m_fractional_scale_manager,
      fs::wp_fractional_scale_manager_v1_traits::Op::GetFractionalScale,
      &fs::wp_fractional_scale_v1_traits::wl_iface(), nullptr, surface);
}

size_t Display::GetOutputIndexByHandle(struct wl_output* output) const {
  for (size_t i = 0; i < m_all_outputs.size(); ++i) {
    if (m_all_outputs[i]->output == output) {
      return i;
    }
  }
  return m_all_outputs.size();
}

void Display::NotifyOutputResized(const output_info_t* oi) {
  const size_t idx = IndexOfOutput(oi);
  if (idx >= m_all_outputs.size()) {
    return;
  }
  const auto width = static_cast<int32_t>(oi->width);
  const auto height = static_cast<int32_t>(oi->height);
  std::vector<WaylandWindow*> snapshot;
  {
    std::lock_guard lock(m_windows_lock);
    snapshot = m_windows;
  }
  for (auto* w : snapshot) {
    w->OnOutputResized(idx, width, height);
  }
}

homescreen::OutputInfo Display::ToOutputInfo(const output_info_t& oi) {
  homescreen::OutputInfo info;
  info.name = oi.name;
  info.width_px = static_cast<int32_t>(oi.width);
  info.height_px = static_cast<int32_t>(oi.height);
  info.mm_width = static_cast<int32_t>(oi.physical_width);
  info.mm_height = static_cast<int32_t>(oi.physical_height);
  info.refresh_hz = oi.refresh_rate;
  // A wl_output a client can see is by definition live. Wayland exposes no EDID
  // serial to clients, and make/model are not retained here.
  info.connected = true;
  info.handle = reinterpret_cast<uint64_t>(oi.output);
  return info;
}

std::vector<homescreen::OutputInfo> Display::EnumerateOutputs() const {
  std::vector<homescreen::OutputInfo> outputs;
  outputs.reserve(m_all_outputs.size());
  for (const auto& oi : m_all_outputs) {
    if (oi && oi->done) {
      outputs.push_back(ToOutputInfo(*oi));
    }
  }
  return outputs;
}

void Display::SetOutputListener(homescreen::IOutputListener* listener) {
  m_output_listener = listener;
  if (listener == nullptr) {
    return;
  }
  // Everything already bound counts as announced. A listener attaching after
  // the registry roundtrip -- which is every listener, since the outputs are
  // bound in the constructor -- reads the current set through
  // EnumerateOutputs() instead. Without this the flag stays false, and two
  // things go wrong: the next `done` on a long-standing output is reported as
  // an arrival, and its removal is not reported at all, because
  // HandleGlobalRemove only notifies for outputs it believes were announced.
  for (const auto& oi : m_all_outputs) {
    // Only the ones EnumerateOutputs() would expose, i.e. those whose first
    // `done` has landed. A global bound but not yet described has genuinely
    // not been announced, and its first `done` is an arrival.
    if (oi && oi->done) {
      oi->announced = true;
    }
  }
}

void Display::EmitOutputDone(output_info_t* oi) {
  if (m_output_listener == nullptr || oi == nullptr) {
    return;
  }
  if (oi->announced) {
    m_output_listener->OnOutputChanged(ToOutputInfo(*oi));
  } else {
    oi->announced = true;
    m_output_listener->OnOutputAdded(ToOutputInfo(*oi));
  }
}

void Display::BindTextInput(struct wl_seat* seat) {
  if (text_input_manager_name_ == 0 || seat == nullptr) {
    return;
  }
  auto ti = std::make_unique<wl::ime::SelectedTextInput>();
  ti->Record(text_input_manager_name_, text_input_manager_version_);
  if (!ti->Bind(registry_, this, reinterpret_cast<wl_proxy*>(seat))) {
    ihs::log::warn("[Display] text-input manager advertised but bind failed");
    return;
  }
  text_inputs_.Add(seat, std::move(ti));
}

void Display::ReleaseSeatInputs(struct wl_seat* seat) {
  if (m_pointer_seat == seat) {
    ReleasePointer();
  }
  if (m_keyboard_seat == seat) {
    ReleaseKeyboard();
  }
  if (m_touch_seat == seat) {
    ReleaseTouch();
  }
}

void Display::BindPointer(struct wl_seat* seat) {
  ihs::log::debug("Pointer Present");
  m_pointer.wl_pointer = wl_seat_get_pointer(seat);
  m_pointer_seat = seat;
  wl_pointer_add_listener(m_pointer.wl_pointer, &pointer_listener, this);
  input_timestamps_.AttachPointer(m_pointer.wl_pointer);
}

void Display::ReleasePointer() {
  if (!m_pointer.wl_pointer) {
    return;
  }
  // Released over the surface, it sends no leave: tell the engine it went, as
  // leave does, or the next pointer's enter adds a device it still has.
  if (m_pointer.inside && m_active_engine) {
    m_active_engine->CoalesceMouseEvent(kFlutterPointerSignalKindNone, kRemove,
                                        0.0, 0.0, 0.0, 0.0, 0, 0,
                                        m_active_view_id);
  }
  m_pointer.inside = false;
  m_pointer.buttons = 0;
  m_pointer.down = false;
  // Detach (destroys the subscription proxy) before releasing the device it
  // references.
  input_timestamps_.AttachPointer(nullptr);
  wl_pointer_release(m_pointer.wl_pointer);
  m_pointer.wl_pointer = nullptr;
  m_pointer_seat = nullptr;
}

void Display::BindKeyboard(struct wl_seat* seat) {
  ihs::log::debug("Keyboard Present");
  // Wrap the raw wl_keyboard in the scanner's CRTP handler (installs its
  // listener); set the back-pointer and register its repeat timerfd on the
  // reactor. This runs on the reactor thread during wl dispatch, so OnKey,
  // the keyboard events and DispatchRepeat all share one thread.
  wl_keyboard* raw = wl_seat_get_keyboard(seat);
  if (wl::SetupHandler(keyboard_, reinterpret_cast<wl_proxy*>(raw))) {
    keyboard_.Get()->app_ = this;
    m_keyboard_seat = seat;
    ArmRepeatFd();
  }
}

void Display::ReleaseKeyboard() {
  if (keyboard_.IsNull()) {
    return;
  }
  ReleaseRepeatFd();
  keyboard_.Reset();
  m_keyboard_seat = nullptr;
}

void Display::BindTouch(struct wl_seat* seat) {
  ihs::log::debug("Touch Present");
  m_touch.touch = wl_seat_get_touch(seat);
  m_touch_seat = seat;
  wl_touch_set_user_data(m_touch.touch, this);
  wl_touch_add_listener(m_touch.touch, &touch_listener, this);
  input_timestamps_.AttachTouch(m_touch.touch);
}

void Display::ReleaseTouch() {
  if (!m_touch.touch) {
    return;
  }
  // Detach (destroys the subscription proxy) before releasing the device it
  // references.
  input_timestamps_.AttachTouch(nullptr);
  wl_touch_release(m_touch.touch);
  m_touch.touch = nullptr;
  m_touch_seat = nullptr;
}

void Display::AdoptSeatInputs() {
  if (!m_wayland_event_mask.pointer && !m_pointer.wl_pointer) {
    if (auto* seat = SeatOffering(m_all_seats, WL_SEAT_CAPABILITY_POINTER)) {
      BindPointer(seat);
    }
  }
  if (!m_wayland_event_mask.keyboard && keyboard_.IsNull()) {
    if (auto* seat = SeatOffering(m_all_seats, WL_SEAT_CAPABILITY_KEYBOARD)) {
      BindKeyboard(seat);
    }
  }
  if (!m_wayland_event_mask.touch && !m_touch.touch) {
    if (auto* seat = SeatOffering(m_all_seats, WL_SEAT_CAPABILITY_TOUCH)) {
      BindTouch(seat);
    }
  }
}

void Display::HandleGlobalRemove(const uint32_t global_name) {
  // A seat can go at runtime: weston destroys the per-client seat when a remote
  // RDP or VNC peer disconnects. Drop only what that seat owned.
  for (auto it = m_all_seats.begin(); it != m_all_seats.end(); ++it) {
    if (it->global_id != global_name) {
      continue;
    }
    ReleaseSeatInputs(it->seat);
    // Its text input was made from it, so goes first.
    text_inputs_.Remove(it->seat);
    if (it->version >= WL_SEAT_RELEASE_SINCE_VERSION) {
      wl_seat_release(it->seat);
    } else {
      wl_seat_destroy(it->seat);
    }
    m_all_seats.erase(it);
    // Another seat that still has what this one held takes over.
    AdoptSeatInputs();
    return;
  }

  // global_remove fires for every global; act only on a matching wl_output.
  for (auto it = m_all_outputs.begin(); it != m_all_outputs.end(); ++it) {
    const auto& oi = *it;
    if (!oi || oi->global_id != global_name) {
      continue;
    }
    // Drop it first, then notify. A listener re-reads the live set through
    // EnumerateOutputs() to decide what the removal means, and it must not
    // still find the output that just went away -- doing so makes a departed
    // output look present and the event look like a no-op.
    const homescreen::OutputInfo gone = ToOutputInfo(*oi);
    const bool was_announced = oi->announced;
    m_all_outputs.erase(it);
    if (m_output_listener != nullptr && was_announced) {
      m_output_listener->OnOutputRemoved(gone);
    }
    return;
  }
}

namespace {

// Themes that ship only the X11 names lack the CSS ones: try the legacy name,
// then the arrow.
wl_cursor* GetCursorOrFallback(wl_cursor_theme* theme, const char* name) {
  static constexpr std::pair<std::string_view, const char*> kLegacyNames[] = {
      {"pointer", "hand2"},
      {"text", "xterm"},
      {"wait", "watch"},
  };
  auto cursor = wl_cursor_theme_get_cursor(theme, name);
  for (const auto& [css_name, legacy_name] : kLegacyNames) {
    if (cursor == nullptr && css_name == name) {
      cursor = wl_cursor_theme_get_cursor(theme, legacy_name);
    }
  }
  if (cursor == nullptr) {
    cursor = wl_cursor_theme_get_cursor(theme, "left_ptr");
  }
  return cursor;
}

}  // namespace

void Display::HideCursor() const {
  wl_pointer_set_cursor(m_pointer.wl_pointer, m_pointer.serial, nullptr, 0, 0);
  // The surface exists only when the compositor is v3 or better and shm
  // arrived; hiding the pointer does not need it, and this is now reached on
  // every pointer enter rather than once.
  if (m_cursor_surface) {
    wl_surface_damage(m_cursor_surface, 0, 0, 0, 0);
    wl_surface_commit(m_cursor_surface);
  }
}

bool Display::ActivateSystemCursor(const int32_t device,
                                   const std::string& kind) const {
  (void)device;

  // Recorded whether or not it takes effect now, so RestoreCursor and
  // ClearCustomCursor have a shape to go back to.
  m_cursor_kind = kind;

  if (!m_enable_cursor) {
    if (!m_pointer.wl_pointer) {
      return true;
    }
    HideCursor();
    return true;
  }

  // A cursor the application supplied outranks the framework's generic shapes.
  // Flutter's mouse tracker resolves a cursor for the region under the pointer
  // on every enter and sends activateSystemCursor("basic"); left alone that
  // overwrites the custom buffer immediately after it is applied, so a custom
  // cursor survives only until the pointer next crosses into the surface.
  // ClearCustomCursor drops the flag before calling through here, so releasing
  // one still works.
  if (m_custom_cursor_active) {
    return true;
  }

  if (m_pointer.wl_pointer) {
    const char* const cursor_name = homescreen::CursorKindToXcursorName(kind);
    if (cursor_name == nullptr) {  // "none" -- hide the cursor.
      HideCursor();
      return true;
    }

    const auto cursor = GetCursorOrFallback(m_cursor_theme, cursor_name);
    if (cursor == nullptr) {
      IHS_DEBUG("Cursor [{}] not found", cursor_name);
      return false;
    }
    const auto cursor_buffer = wl_cursor_image_get_buffer(cursor->images[0]);
    if (cursor_buffer && m_cursor_surface) {
      wl_pointer_set_cursor(m_pointer.wl_pointer, m_pointer.serial,
                            m_cursor_surface,
                            static_cast<int32_t>(cursor->images[0]->hotspot_x),
                            static_cast<int32_t>(cursor->images[0]->hotspot_y));
      wl_surface_attach(m_cursor_surface, cursor_buffer, 0, 0);
      wl_surface_damage(m_cursor_surface, 0, 0,
                        static_cast<int32_t>(cursor->images[0]->width),
                        static_cast<int32_t>(cursor->images[0]->height));
      wl_surface_commit(m_cursor_surface);
    } else {
      IHS_DEBUG("Failed to set cursor: Invalid Cursor Buffer");
      return false;
    }
  }

  return true;
}

void Display::ReleaseCustomCursor() {
  if (m_custom_cursor_buffer) {
    wl_buffer_destroy(m_custom_cursor_buffer);
    m_custom_cursor_buffer = nullptr;
  }
  if (m_custom_cursor_pool) {
    wl_shm_pool_destroy(m_custom_cursor_pool);
    m_custom_cursor_pool = nullptr;
  }
  if (m_custom_cursor_data) {
    munmap(m_custom_cursor_data, m_custom_cursor_size);
    m_custom_cursor_data = nullptr;
    m_custom_cursor_size = 0;
  }
}

bool Display::SetCustomCursor(const int32_t device,
                              const std::vector<uint8_t>& pixels,
                              const int32_t width,
                              const int32_t height,
                              const int32_t hotspot_x,
                              const int32_t hotspot_y) {
  (void)device;

  if (width <= 0 || height <= 0) {
    IHS_DEBUG("Custom cursor: {}x{} is not a size", width, height);
    return false;
  }
  const auto stride = static_cast<size_t>(width) * 4;
  const size_t needed = stride * static_cast<size_t>(height);
  // Checked rather than trusted: the pixels cross a channel from another
  // language, and a short buffer here is a read past the end of the mapping
  // the compositor is about to draw from.
  if (pixels.size() != needed) {
    IHS_DEBUG("Custom cursor: got {} bytes, {}x{} needs {}", pixels.size(),
              width, height, needed);
    return false;
  }
  if (!m_shm || !m_cursor_surface || !m_pointer.wl_pointer) {
    IHS_DEBUG("Custom cursor: no shm, cursor surface or pointer");
    return false;
  }

  // A fresh mapping per cursor. These are a few tens of KiB and change when
  // the application changes its art, not per frame, so reusing one would buy
  // nothing and would have to handle the size changing anyway.
  const int fd = memfd_create("ihs-cursor", MFD_CLOEXEC);
  if (fd < 0) {
    IHS_DEBUG("Custom cursor: memfd_create failed: {}", strerror(errno));
    return false;
  }
  if (ftruncate(fd, static_cast<off_t>(needed)) < 0) {
    IHS_DEBUG("Custom cursor: ftruncate failed: {}", strerror(errno));
    close(fd);
    return false;
  }
  void* data = mmap(nullptr, needed, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED) {
    IHS_DEBUG("Custom cursor: mmap failed: {}", strerror(errno));
    close(fd);
    return false;
  }
  std::memcpy(data, pixels.data(), needed);

  wl_shm_pool* pool =
      wl_shm_create_pool(m_shm, fd, static_cast<int32_t>(needed));
  // The pool holds its own reference to the fd, so ours is done either way.
  close(fd);
  if (!pool) {
    munmap(data, needed);
    return false;
  }
  // ARGB8888 is the one format every compositor must support, and it is what
  // a toolkit hands over: premultiplied, little-endian BGRA in memory.
  wl_buffer* buffer = wl_shm_pool_create_buffer(pool, 0, width, height,
                                                static_cast<int32_t>(stride),
                                                WL_SHM_FORMAT_ARGB8888);
  if (!buffer) {
    wl_shm_pool_destroy(pool);
    munmap(data, needed);
    return false;
  }

  // Only now is the old one unreachable: a failure above leaves the cursor
  // that was working alone rather than clearing it.
  ReleaseCustomCursor();
  m_custom_cursor_pool = pool;
  m_custom_cursor_buffer = buffer;
  m_custom_cursor_data = data;
  m_custom_cursor_size = needed;
  m_custom_cursor_width = width;
  m_custom_cursor_height = height;
  m_custom_cursor_hotspot_x = hotspot_x;
  m_custom_cursor_hotspot_y = hotspot_y;
  m_custom_cursor_active = true;

  ApplyCustomCursor();
  return true;
}

void Display::ApplyCustomCursor() const {
  if (!m_custom_cursor_buffer || !m_cursor_surface || !m_pointer.wl_pointer) {
    return;
  }
  wl_pointer_set_cursor(m_pointer.wl_pointer, m_pointer.serial,
                        m_cursor_surface, m_custom_cursor_hotspot_x,
                        m_custom_cursor_hotspot_y);
  wl_surface_attach(m_cursor_surface, m_custom_cursor_buffer, 0, 0);
  wl_surface_damage(m_cursor_surface, 0, 0, m_custom_cursor_width,
                    m_custom_cursor_height);
  wl_surface_commit(m_cursor_surface);
}

void Display::RestoreCursor() const {
  if (!m_pointer.wl_pointer) {
    return;
  }
  if (m_custom_cursor_active) {
    ApplyCustomCursor();
    return;
  }
  // Not an error worth reporting: the shape is whatever the application last
  // asked for, and a theme that cannot supply it has already said so once.
  (void)ActivateSystemCursor(0, m_cursor_kind);
}

bool Display::ClearCustomCursor(const int32_t device) {
  if (!m_custom_cursor_active) {
    return true;
  }
  m_custom_cursor_active = false;
  ReleaseCustomCursor();
  // Back to whatever the theme calls "basic", which is where the cursor would
  // have been had nothing set a custom one.
  return ActivateSystemCursor(device, "basic");
}

int32_t Display::GetBufferScale(uint32_t index) const {
  if (index < m_all_outputs.size()) {
    if (m_buffer_scale_enable) {
      if (m_all_outputs[index]->scale == 0) {
        return 1;
      }
      return m_all_outputs[index]->scale;
    }
    return static_cast<int32_t>(kDefaultBufferScale);
  }
  IHS_DEBUG("GetBufferScale: Invalid output index: {}", index);
  return static_cast<int32_t>(kDefaultBufferScale);
}

std::pair<int32_t, int32_t> Display::GetVideoModeSize(uint32_t index) const {
  if (index < m_all_outputs.size()) {
    return {m_all_outputs[index]->width, m_all_outputs[index]->height};
  }
  IHS_DEBUG("GetVideoModeSize: Invalid output index: {}", index);
  return {0, 0};
}

double Display::GetRefreshRate(uint32_t index) const {
  if (index < m_all_outputs.size()) {
    return m_all_outputs[index]->refresh_rate;
  }
  IHS_DEBUG("GetRefreshRate: Invalid output index: {}", index);
  return 0;
}

double Display::GetMaxRefreshRate() const {
  double max_refresh_rate = 0;
  for (const auto& output : m_all_outputs) {
    max_refresh_rate = std::max(max_refresh_rate, output->refresh_rate);
  }
  return max_refresh_rate;
}

void Display::wayland_event_mask_print(struct wayland_event_mask const& mask) {
  const std::string out;
  std::stringstream ss(out);
  ss << "Wayland Event Mask";
  if (mask.pointer)
    ss << "\n\tpointer";
  if (mask.pointer_axis)
    ss << "\n\tpointer-axis";
  if (mask.pointer_buttons)
    ss << "\n\tpointer-buttons";
  if (mask.pointer_motion)
    ss << "\n\tpointer-motion";
  if (mask.keyboard)
    ss << "\n\tkeyboard";
  if (mask.touch)
    ss << "\n\ttouch";

  ihs::log::info(ss.str());
}

void Display::wayland_event_mask_update(
    const std::string& ignore_wayland_events,
    struct wayland_event_mask& mask) {
  std::string events;
  events.reserve(ignore_wayland_events.size());
  for (const char event : ignore_wayland_events) {
    if (event != ' ' && event != '"')
      events += event;
  }

  std::transform(
      events.begin(), events.end(), events.begin(),
      [](const char c) { return std::tolower(static_cast<unsigned char>(c)); });

  std::stringstream ss(events);
  while (ss.good()) {
    std::string event;
    getline(ss, event, ',');
    if (event == "pointer")
      mask.pointer = true;
    else if (event == "pointer-axis")
      mask.pointer_axis = true;
    else if (event == "pointer-buttons")
      mask.pointer_buttons = true;
    else if (event == "pointer-motion")
      mask.pointer_motion = true;
    else if (event == "keyboard")
      mask.keyboard = true;
    else if (event == "touch")
      mask.touch = true;
    else if (!event.empty())
      ihs::log::warn("Unknown Wayland Event Mask: [{}]", event);
  }
  if (!ignore_wayland_events.empty()) {
    wayland_event_mask_print(mask);
  }
}
