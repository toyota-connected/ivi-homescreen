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
    BindTextInput(si->seat);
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
  // repeat timerfds by the keyboard handlers, the display fd by libwayland),
  // so release() — never close() — them before the optionals are destroyed.
  for (const auto& seat : m_all_seats) {
    ReleaseRepeatFd(*seat);
  }
  ReleaseWaylandFd();
  // Tear down the text_input/manager proxies before the seats + display go
  // away.
  text_inputs_.Clear();
  // Each seat sends its wl_keyboard teardown, frees the handler's xkb
  // objects and timerfd, and releases its pointer, touch and cursor surface,
  // while the connection is alive.
  m_all_seats.clear();
  ReleaseCustomCursor();
  // Destroy the zwp_input_timestamps_v1 manager while the display connection
  // is still alive.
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
    const int32_t ordinal = FreeSeatOrdinal(d->m_all_seats);
    d->m_all_seats.push_back(
        std::make_shared<Seat>(d, name, seat_version, seat, ordinal));
    IHS_DEBUG("Wayland: Seat [{}], ordinal {}", d->m_all_seats.size(), ordinal);
    wl_seat_add_listener(seat, &seat_listener, d->m_all_seats.back().get());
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
  // Bound by the Vulkan WSI on its own; we only need to know it is there.
  else if (iface == "wp_fifo_manager_v1") {
    d->has_fifo_ = true;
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
                                       struct wl_seat* /* seat */,
                                       uint32_t caps) {
  auto* s = static_cast<Seat*>(data);
  s->caps = caps;
  s->display->UpdateSeatInputs(*s);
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
  auto* s = static_cast<Seat*>(data);
  auto* d = s->display;
  auto& p = s->pointer;
  s->pointer_surface = surface;
  s->pointer_target = d->TargetFor(surface);

  p.event.surface_x = wl_fixed_to_double(sx);
  p.event.surface_y = wl_fixed_to_double(sy);
  p.serial = serial;
  p.inside = true;
  // Buttons already held belong to a press the engine never saw.
  p.buttons = 0;
  p.down = false;

  // The cursor image is undefined on enter until the client sets it with this
  // enter's serial, so a shape set once survives only until the pointer leaves
  // the surface. Re-assert it here, before the engine hears about the enter:
  // the application should not have to re-send a cursor it has not changed.
  d->RestoreCursor(*s);

  if (const auto& t = s->pointer_target; t.engine) {
    t.engine->CoalesceMouseEvent(kFlutterPointerSignalKindNone, kAdd,
                                 p.event.surface_x, p.event.surface_y, 0.0, 0.0,
                                 0, 0, t.view_id,
                                 SeatPointerDevice(s->ordinal));
  }
}

void Display::pointer_handle_leave(void* data,
                                   struct wl_pointer* /* pointer */,
                                   uint32_t serial,
                                   struct wl_surface* /* surface */) {
  auto* s = static_cast<Seat*>(data);
  auto& p = s->pointer;

  p.serial = serial;
  p.inside = false;

  // A remove while down is taken by the engine as a cancel of the gesture.
  if (const auto& t = s->pointer_target; t.engine) {
    t.engine->CoalesceMouseEvent(kFlutterPointerSignalKindNone, kRemove, 0.0,
                                 0.0, 0.0, 0.0, 0, 0, t.view_id,
                                 SeatPointerDevice(s->ordinal));
  }
  p.buttons = 0;
  p.down = false;
  s->pointer_surface = nullptr;
}

void Display::pointer_handle_motion(void* data,
                                    struct wl_pointer* pointer,
                                    uint32_t /* time */,
                                    wl_fixed_t sx,
                                    wl_fixed_t sy) {
  auto* s = static_cast<Seat*>(data);
  auto* d = s->display;
  auto& p = s->pointer;
  // Take BEFORE the mask gate: motion carries a wl timestamp, so a
  // zwp_input_timestamps_v1 stamp may be pending for it. Consuming it even
  // when the event is dropped keeps a stale stamp from attaching to a later
  // event.
  const uint64_t ts_us = d->input_timestamps_.TakeTimeUs(pointer);
  d->NoteInput(ts_us);

  if (!d->m_wayland_event_mask.pointer_motion) {
    p.event.surface_x = wl_fixed_to_double(sx);
    p.event.surface_y = wl_fixed_to_double(sy);

    if (const auto& t = s->pointer_target; t.engine) {
      const FlutterPointerPhase phase =
          pointerButtonStatePressed(&p) ? kMove : kHover;
      t.engine->CoalesceMouseEvent(kFlutterPointerSignalKindNone, phase,
                                   p.event.surface_x, p.event.surface_y, 0.0,
                                   0.0, p.buttons, ts_us, t.view_id,
                                   SeatPointerDevice(s->ordinal));
    }
  }
}

void Display::pointer_handle_button(void* data,
                                    struct wl_pointer* pointer,
                                    uint32_t serial,
                                    uint32_t /* time */,
                                    uint32_t button,
                                    uint32_t state) {
  auto* s = static_cast<Seat*>(data);
  auto* d = s->display;
  auto& p = s->pointer;
  // Take before the mask gate (see pointer_handle_motion).
  const uint64_t ts_us = d->input_timestamps_.TakeTimeUs(pointer);
  d->NoteInput(ts_us);
  if (!d->m_wayland_event_mask.pointer_buttons) {
    p.event.button = button;
    p.event.state = state;
    p.serial = serial;

    // The engine wants down, then moves, then up, with a change of buttons
    // while down sent as a move. A release whose press it never saw is
    // dropped.
    const uint32_t bit = FlutterButtonFor(button);
    if (bit == 0) {
      return;
    }
    FlutterPointerPhase phase{};
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
      p.buttons |= bit;
      phase = p.down ? kMove : kDown;
      p.down = true;
    } else {
      if ((p.buttons & bit) == 0) {
        return;
      }
      p.buttons &= ~bit;
      phase = p.buttons != 0 ? kMove : kUp;
      p.down = p.buttons != 0;
    }

    if (const auto& t = s->pointer_target; t.engine) {
      t.engine->CoalesceMouseEvent(kFlutterPointerSignalKindNone, phase,
                                   p.event.surface_x, p.event.surface_y, 0.0,
                                   0.0, p.buttons, ts_us, t.view_id,
                                   SeatPointerDevice(s->ordinal));
    }
  }
}

void Display::pointer_handle_axis(void* data,
                                  struct wl_pointer* pointer,
                                  uint32_t time,
                                  uint32_t axis,
                                  wl_fixed_t value) {
  auto* s = static_cast<Seat*>(data);
  auto* d = s->display;
  auto& p = s->pointer;
  // Take before the mask gate (see pointer_handle_motion).
  const uint64_t ts_us = d->input_timestamps_.TakeTimeUs(pointer);
  d->NoteInput(ts_us);
  if (axis > WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
    return;
  }
  if (!d->m_wayland_event_mask.pointer_axis) {
    p.event.time = time;
    p.event.axes[axis].value = wl_fixed_to_double(value);

    if (const auto& t = s->pointer_target; t.engine) {
      t.engine->CoalesceMouseEvent(kFlutterPointerSignalKindScroll,
                                   p.down ? kMove : kHover, p.event.surface_x,
                                   p.event.surface_y, p.event.axes[1].value,
                                   p.event.axes[0].value, p.buttons, ts_us,
                                   t.view_id, SeatPointerDevice(s->ordinal));
    }
  }
}

void Display::pointer_handle_frame(void* /* data */,
                                   struct wl_pointer* /* wl_pointer */) {}

void Display::pointer_handle_axis_source(void* /* data */,
                                         struct wl_pointer* /* wl_pointer */,
                                         uint32_t /* axis_source */) {}

void Display::pointer_handle_axis_stop(void* data,
                                       struct wl_pointer* wl_pointer,
                                       uint32_t /* time */,
                                       uint32_t /* axis */) {
  // axis_stop carries a wl timestamp, so a high-resolution stamp may be
  // pending for it even though the event itself is not forwarded; discard it
  // so it can't attach to the next motion/button/axis.
  (void)static_cast<Seat*>(data)->display->input_timestamps_.TakeTimeUs(
      wl_pointer);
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

void Display::Seat::OnKey(const wl::KeyEvent& ev) {
  display->OnKey(*this, ev);
}

void Display::Seat::OnKeymap(xkb_keymap* keymap) {
  display->OnKeymap(*this, keymap);
}

void Display::Seat::OnKeyboardLeave() {
  display->OnKeyboardLeave(*this);
}

void Display::OnKey(Seat& seat, const wl::KeyEvent& ev) {
  // Runs on the reactor thread for both real key events and repeat ticks. The
  // handler already resolved keysym + effective modifiers from its xkb_state;
  // mirror the old keyboard_handle_key dispatch exactly (evdev → XKB scancode
  // is ev.key + 8). KeyCallback re-posts onto the engine strand.
  if (!m_view_controller_state) {
    return;
  }
  const bool released = ev.state == WL_KEYBOARD_KEY_STATE_RELEASED;
  if (!m_keys.Key(&seat, ev.key, !released, ev.repeat)) {
    return;
  }
  // The engine turns a scancode into text with the keymap it was last sent;
  // a key from another keyboard goes with that keyboard's.
  if (m_keymap_seat != &seat && seat.keymap != nullptr) {
    m_keymap_seat = &seat;
    SendKeymap(seat.keymap);
  }
  KeyCallback(m_view_controller_state, released, ev.keysym, ev.key + 8u,
              ev.modifiers);
}

void Display::OnKeymap(Seat& seat, xkb_keymap* keymap) {
  if (keymap == nullptr) {
    return;
  }
  // The handler owns the compiled keymap; the seat keeps a ref so it can be
  // sent again when this keyboard's keys follow another's.
  xkb_keymap_ref(keymap);
  if (seat.keymap != nullptr) {
    xkb_keymap_unref(seat.keymap);
  }
  seat.keymap = keymap;
  m_keymap_seat = &seat;
  SendKeymap(keymap);
}

void Display::SendKeymap(xkb_keymap* keymap) {
  // Post KeymapChangedCallback onto the platform strand so the
  // TextInputPlugin state mutation is serialized with the key-event
  // callbacks; ref the keymap so it outlives the post.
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

void Display::SeatKeyboard::OnEnter(const uint32_t serial,
                                    wl_proxy* surface,
                                    wl_array* keys) {
  wl::KeyboardHandler<Seat>::OnEnter(serial, surface, keys);
  if (app_ != nullptr) {
    app_->display->OnKeyboardFocus(*app_,
                                   reinterpret_cast<wl_surface*>(surface));
  }
}

void Display::SeatKeyboard::OnLeave(const uint32_t serial, wl_proxy* surface) {
  if (app_ != nullptr) {
    app_->display->OnKeyboardFocus(*app_, nullptr);
  }
  wl::KeyboardHandler<Seat>::OnLeave(serial, surface);
}

bool Display::KeyboardOn(const SurfaceTarget& target) const {
  return std::any_of(m_all_seats.begin(), m_all_seats.end(),
                     [&target](const std::shared_ptr<Seat>& s) {
                       return s->kb_target.engine == target.engine &&
                              s->kb_target.view_id == target.view_id;
                     });
}

void Display::OnKeyboardFocus(Seat& seat, wl_surface* surface) {
  const SurfaceTarget before = seat.kb_target;
  const SurfaceTarget target =
      surface != nullptr ? TargetFor(surface) : SurfaceTarget{};
  seat.kb_surface = surface;
  seat.kb_target = target;
  const bool same =
      target.engine == before.engine && target.view_id == before.view_id;
  // A view has focus while any seat's keyboard is on it.
  if (before.engine != nullptr && !same && !KeyboardOn(before)) {
    before.engine->SendViewFocus(before.view_id, false);
  }
  if (target.engine != nullptr && !same) {
    // Only the first keyboard to arrive is news to the engine.
    const bool first = std::none_of(
        m_all_seats.begin(), m_all_seats.end(),
        [&](const std::shared_ptr<Seat>& s) {
          return s.get() != &seat && s->kb_target.engine == target.engine &&
                 s->kb_target.view_id == target.view_id;
        });
    if (first) {
      target.engine->SendViewFocus(target.view_id, true);
    }
  }
  // The IME's cursor rectangle follows the keyboard that moved last, or with
  // this one gone, any other that still has a view.
  const Seat* focus = target.engine != nullptr ? &seat : nullptr;
  for (const auto& s : m_all_seats) {
    if (focus == nullptr && s->kb_target.engine != nullptr) {
      focus = s.get();
    }
  }
  if (focus == nullptr) {
    text_inputs_.SetFocusView(std::nullopt);
    return;
  }
  text_inputs_.SetFocusView(TextInputSeats<wl::ime::SelectedTextInput>::View{
      focus->kb_target.engine, focus->kb_target.view_id});
}

void Display::OnKeyboardLeave(Seat& seat) {
  // This keyboard's keys are forgotten, as a lone keyboard's were.
  m_keys.Drop(&seat);
  // Keyboard focus left the shell. Post FocusLostCallback onto the platform
  // strand so the TextInputPlugin preedit reset is serialized with the
  // key-event callbacks; not while another keyboard still has focus, whose
  // held keys the callback would forget. (wl::KeyboardHandler already
  // stopped key-repeat.)
  const bool another =
      std::any_of(m_all_seats.begin(), m_all_seats.end(),
                  [&seat](const std::shared_ptr<Seat>& s) {
                    return s.get() != &seat && s->kb_surface != nullptr;
                  });
  if (another || !m_view_controller_state) {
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

// All wl_touch handlers run on the wayland event thread, so a seat's touch
// state needs no locking. down/up/motion only accumulate into the seat's
// touch_frame; the batch is handed to the engine on wl_touch.frame — the
// protocol's atomicity boundary (everything between two frame events is one
// logically-simultaneous hardware scan). A 10-finger update therefore reaches
// the engine as one group (one lock, one main-loop wake, one
// FlutterEngineSendPointerEvent call → one UI-thread task in the engine)
// instead of ten independent submissions that can be split across flushes
// mid-scan.

void Display::touch_handle_down(void* data,
                                struct wl_touch* wl_touch,
                                uint32_t /* serial */,
                                uint32_t /* time */,
                                struct wl_surface* surface,
                                int32_t id,
                                wl_fixed_t x_w,
                                wl_fixed_t y_w) {
  auto* s = static_cast<Seat*>(data);
  // Take FIRST: the pending high-res stamp belongs to this event, not to the
  // frame a possible engine-switch flush below sends out.
  const uint64_t ts_us = s->display->input_timestamps_.TakeTimeUs(wl_touch);

  // Contacts must not straddle engines, or views of one engine, within one
  // batch: if a new contact lands on a surface that is another engine's or
  // another view's, flush what belongs to the previous one first.
  const SurfaceTarget target = s->display->TargetFor(surface);
  if (target.engine != s->touch_target.engine ||
      target.view_id != s->touch_target.view_id) {
    s->touch_frame.Flush();
  }
  s->touch_target = target;

  s->touch_frame.Down(id, wl_fixed_to_double(x_w), wl_fixed_to_double(y_w),
                      ts_us);
}

void Display::touch_handle_up(void* data,
                              struct wl_touch* wl_touch,
                              uint32_t /* serial */,
                              uint32_t /* time */,
                              int32_t id) {
  auto* s = static_cast<Seat*>(data);
  // Take before the unknown-id early return: up carries a wl timestamp, so a
  // pending stamp must be consumed even for dropped events.
  const uint64_t ts_us = s->display->input_timestamps_.TakeTimeUs(wl_touch);

  // No flush here. #714 flushed on up to cover weston <= 11 dropping the
  // post-up frame, which split every multi-contact scan; the dispatch-round
  // flush in PollEvents / ArmWaylandRead covers that compositor instead. See
  // touch_frame.h.
  s->touch_frame.Up(id, ts_us);
}

void Display::touch_handle_motion(void* data,
                                  struct wl_touch* wl_touch,
                                  uint32_t /* time */,
                                  int32_t id,
                                  wl_fixed_t x_w,
                                  wl_fixed_t y_w) {
  auto* s = static_cast<Seat*>(data);
  // Take before the unknown-id early return (see touch_handle_up).
  const uint64_t ts_us = s->display->input_timestamps_.TakeTimeUs(wl_touch);
  s->touch_frame.Motion(id, wl_fixed_to_double(x_w), wl_fixed_to_double(y_w),
                        ts_us);
}

void Display::touch_handle_cancel(void* data, struct wl_touch* /* wl_touch */) {
  IHS_DEBUG("touch_handle_cancel");
  // Every active contact must be canceled in the engine, not just device 0: a
  // contact left in the down phase trips FML_DCHECK(!state.is_down) in the
  // engine's PointerDataPacketConverter on the next session's down for that
  // device, and leaks its gesture-arena entry in the framework.
  static_cast<Seat*>(data)->touch_frame.Cancel();
}

void Display::touch_handle_frame(void* data, struct wl_touch* /* wl_touch */) {
  static_cast<Seat*>(data)->touch_frame.Frame();
}

void Display::DeliverTouchFrame(Seat& seat,
                                const ihs::TouchEvent* events,
                                const std::size_t count,
                                const uint64_t frame_time_us) {
  if (seat.touch_target.engine == nullptr) {
    return;
  }
  IHS_TRACE("[touch] seat {} scan: {} contact update(s), stamp {}",
            seat.ordinal, count, frame_time_us);
  // One motion-to-photon sample per scan, not one per contact.
  NoteInput(frame_time_us);
  // The accumulator numbers contacts by wl_touch id; the engine needs them
  // apart from every other seat's.
  seat.touch_scan.assign(events, events + count);
  for (auto& e : seat.touch_scan) {
    e.device = SeatTouchDevice(seat.ordinal, e.device);
  }
  seat.touch_target.engine->CoalesceTouchFrame(
      seat.touch_scan.data(), count, frame_time_us, seat.touch_target.view_id);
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
  for (const auto& seat : m_all_seats) {
    seat->touch_frame.EndOfDispatch();
  }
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
                       for (const auto& seat : m_all_seats) {
                         seat->touch_frame.EndOfDispatch();
                       }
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

void Display::ArmRepeatFd(Seat& seat) {
  // ioc_ is wired by App after construction; the constructor's seat enumeration
  // can create the keyboard before then, so defer arming until StartEvents.
  if (!ioc_ || seat.keyboard.IsNull() || seat.repeat_fd) {
    return;
  }
  const int fd = seat.keyboard.Get()->GetRepeatFd();
  if (fd < 0) {
    return;
  }
  // The timerfd is owned by the keyboard handler; the descriptor must not close
  // it (released in ReleaseRepeatFd). Registered on the App-owned reactor.
  seat.repeat_fd.emplace(*ioc_, fd);
  for (const auto& s : m_all_seats) {
    if (s.get() == &seat) {
      ArmRepeatWait(s);
    }
  }
}

void Display::ArmRepeatWait(const std::shared_ptr<Seat>& seat) {
  // The handler holds the seat weakly: one already queued when the seat goes
  // runs after the seat is gone.
  std::weak_ptr<Seat> weak = seat;
  seat->repeat_fd->async_wait(asio::posix::stream_descriptor::wait_read,
                              [weak](const std::error_code& ec) {
                                const auto s = weak.lock();
                                if (ec || !s || !s->repeat_fd) {
                                  return;
                                }
                                // Re-resolves keysym/modifiers from the
                                // handler's xkb_state on this (reactor) thread,
                                // then re-arms.
                                if (!s->keyboard.IsNull()) {
                                  s->keyboard.Get()->DispatchRepeat();
                                }
                                ArmRepeatWait(s);
                              });
}

void Display::ReleaseRepeatFd(Seat& seat) {
  if (!seat.repeat_fd) {
    return;
  }
  std::error_code ec;
  seat.repeat_fd->cancel(ec);
  seat.repeat_fd->release();  // detach without closing the handler's timerfd
  seat.repeat_fd.reset();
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
  for (const auto& seat : m_all_seats) {
    ArmRepeatFd(*seat);
  }
}

void Display::StopEvents() {
  // App owns and stops the reactor; this connection only detaches its own
  // descriptors from the (libwayland / handler) fds. Called from ~App after the
  // reactor has stopped, so no concurrent reactor access — cancel + release
  // directly (release() never closes the borrowed fds).
  for (const auto& seat : m_all_seats) {
    ReleaseRepeatFd(*seat);
  }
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
      for (const auto& seat : m_all_seats) {
        if (seat->kb_surface == surface && seat->kb_target.engine == nullptr) {
          OnKeyboardFocus(*seat, surface);
        }
      }
    });
  }
  // An added view's surface is only a route; a pointer that entered the
  // engine's own surface before it was routed sends there from now on.
  if (view_id == 0) {
    for (const auto& seat : m_all_seats) {
      if (seat->pointer.inside && seat->pointer_target.engine == nullptr) {
        seat->pointer_target = SurfaceTarget{engine, 0};
      }
    }
  }
}

void Display::ForgetSurface(wl_surface* surface) {
  const auto it = m_surface_engine_map.find(surface);
  if (it == m_surface_engine_map.end()) {
    return;
  }
  const SurfaceTarget gone = it->second;
  m_surface_engine_map.erase(it);
  const auto is_gone = [&gone](const SurfaceTarget& t) {
    return gone.view_id != 0 && t.engine == gone.engine &&
           t.view_id == gone.view_id;
  };
  for (const auto& seat : m_all_seats) {
    // Pointer input still aimed at the surface goes to view 0 until the
    // compositor names the next one: the view behind it is gone from the
    // engine.
    if (seat->pointer_surface == surface) {
      seat->pointer_surface = nullptr;
    }
    if (is_gone(seat->pointer_target)) {
      seat->pointer_target.view_id = 0;
    }
    // The view is gone from the engine; no focus event for it.
    if (seat->kb_surface == surface) {
      seat->kb_surface = nullptr;
      seat->kb_target = {};
    }
    // A touch sequence that began there is dropped, not handed to view 0
    // without its down; the next down picks its own target.
    if (is_gone(seat->touch_target)) {
      seat->touch_target = {};
    }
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

Display::Seat::Seat(Display* display,
                    const uint32_t global_id,
                    const uint32_t version,
                    wl_seat* seat,
                    const int32_t ordinal)
    : display(display),
      global_id(global_id),
      version(version),
      seat(seat),
      ordinal(ordinal),
      touch_frame(
          [this](const ihs::TouchEvent* events,
                 const std::size_t count,
                 const uint64_t frame_time_us) {
            this->display->DeliverTouchFrame(*this, events, count,
                                             frame_time_us);
          },
          static_cast<std::size_t>(kMaxPointerEvent)) {}

Display::Seat::~Seat() {
  // At teardown or after the seat's global went: the engine is not told, and
  // the devices go before the seat they came from.
  ReleaseRepeatFd(*this);
  keyboard.Reset();
  if (keymap != nullptr) {
    xkb_keymap_unref(keymap);
  }
  if (pointer.wl_pointer != nullptr) {
    display->input_timestamps_.Detach(pointer.wl_pointer);
    wl_pointer_release(pointer.wl_pointer);
  }
  if (touch != nullptr) {
    display->input_timestamps_.Detach(touch);
    wl_touch_release(touch);
  }
  if (cursor_surface != nullptr) {
    wl_surface_destroy(cursor_surface);
  }
  if (version >= WL_SEAT_RELEASE_SINCE_VERSION) {
    wl_seat_release(seat);
  } else {
    wl_seat_destroy(seat);
  }
}

void Display::UpdateSeatInputs(Seat& seat) {
  const auto want = [&seat](const uint32_t cap, const bool masked) {
    return !masked && (seat.caps & cap) != 0;
  };
  if (want(WL_SEAT_CAPABILITY_POINTER, m_wayland_event_mask.pointer)) {
    BindPointer(seat);
  } else {
    ReleasePointer(seat);
  }
  if (want(WL_SEAT_CAPABILITY_KEYBOARD, m_wayland_event_mask.keyboard)) {
    BindKeyboard(seat);
  } else {
    ReleaseKeyboard(seat);
  }
  if (want(WL_SEAT_CAPABILITY_TOUCH, m_wayland_event_mask.touch)) {
    BindTouch(seat);
  } else {
    ReleaseTouch(seat);
  }
}

void Display::BindPointer(Seat& seat) {
  if (seat.pointer.wl_pointer != nullptr) {
    return;
  }
  ihs::log::debug("Seat {}: pointer present", seat.ordinal);
  seat.pointer = {};
  seat.pointer.wl_pointer = wl_seat_get_pointer(seat.seat);
  wl_pointer_add_listener(seat.pointer.wl_pointer, &pointer_listener, &seat);
  input_timestamps_.AttachPointer(seat.pointer.wl_pointer);
}

void Display::ReleasePointer(Seat& seat) {
  auto& p = seat.pointer;
  if (!p.wl_pointer) {
    return;
  }
  // Released over the surface, it sends no leave: tell the engine it went, as
  // leave does, or the device stays added there.
  if (p.inside && seat.pointer_target.engine) {
    seat.pointer_target.engine->CoalesceMouseEvent(
        kFlutterPointerSignalKindNone, kRemove, 0.0, 0.0, 0.0, 0.0, 0, 0,
        seat.pointer_target.view_id, SeatPointerDevice(seat.ordinal));
  }
  // Detach (destroys the subscription proxy) before releasing the device it
  // references.
  input_timestamps_.Detach(p.wl_pointer);
  wl_pointer_release(p.wl_pointer);
  p = {};
  seat.pointer_surface = nullptr;
  seat.pointer_target = {};
}

void Display::BindKeyboard(Seat& seat) {
  if (!seat.keyboard.IsNull()) {
    return;
  }
  ihs::log::debug("Seat {}: keyboard present", seat.ordinal);
  // Wrap the raw wl_keyboard in the scanner's CRTP handler (installs its
  // listener); set the back-pointer and register its repeat timerfd on the
  // reactor. This runs on the reactor thread during wl dispatch, so OnKey,
  // the keyboard events and DispatchRepeat all share one thread.
  wl_keyboard* raw = wl_seat_get_keyboard(seat.seat);
  if (wl::SetupHandler(seat.keyboard, reinterpret_cast<wl_proxy*>(raw))) {
    seat.keyboard.Get()->app_ = &seat;
    ArmRepeatFd(seat);
  }
}

void Display::ReleaseKeyboard(Seat& seat) {
  if (seat.keyboard.IsNull()) {
    return;
  }
  // Released with focus, it sends no leave: its view loses this keyboard's
  // focus, and its keys are forgotten, as a leave does.
  if (seat.kb_surface != nullptr) {
    OnKeyboardFocus(seat, nullptr);
    OnKeyboardLeave(seat);
  }
  m_keys.Drop(&seat);
  ReleaseRepeatFd(seat);
  seat.keyboard.Reset();
  if (m_keymap_seat == &seat) {
    m_keymap_seat = nullptr;
  }
}

void Display::BindTouch(Seat& seat) {
  if (seat.touch != nullptr) {
    return;
  }
  ihs::log::debug("Seat {}: touch present", seat.ordinal);
  seat.touch = wl_seat_get_touch(seat.seat);
  wl_touch_add_listener(seat.touch, &touch_listener, &seat);
  input_timestamps_.AttachTouch(seat.touch);
}

void Display::ReleaseTouch(Seat& seat) {
  if (seat.touch == nullptr) {
    return;
  }
  // Contacts still down are canceled in the engine, or they stay down there.
  seat.touch_frame.Cancel();
  // Detach (destroys the subscription proxy) before releasing the device it
  // references.
  input_timestamps_.Detach(seat.touch);
  wl_touch_release(seat.touch);
  seat.touch = nullptr;
  seat.touch_target = {};
}

void Display::HandleGlobalRemove(const uint32_t global_name) {
  // A seat can go at runtime: weston destroys the per-client seat when a remote
  // RDP or VNC peer disconnects. Only what that seat had goes with it.
  for (auto it = m_all_seats.begin(); it != m_all_seats.end(); ++it) {
    Seat& seat = **it;
    if (seat.global_id != global_name) {
      continue;
    }
    // The engine hears that its pointer, keys and contacts went.
    ReleasePointer(seat);
    ReleaseKeyboard(seat);
    ReleaseTouch(seat);
    // Its text input was made from it, so goes first.
    text_inputs_.Remove(seat.seat);
    m_all_seats.erase(it);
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

void Display::OnReactor(std::function<void()> fn) const {
  if (ioc_ != nullptr) {
    asio::post(*ioc_, std::move(fn));
  } else {
    fn();
  }
}

template <typename Fn>
void Display::ForDeviceSeats(const int32_t device, Fn&& fn) const {
  const int32_t ordinal = SeatOrdinalOfDevice(device);
  const bool known = std::any_of(m_all_seats.begin(), m_all_seats.end(),
                                 [ordinal](const std::shared_ptr<Seat>& s) {
                                   return s->ordinal == ordinal;
                                 });
  for (const auto& seat : m_all_seats) {
    if (!known || seat->ordinal == ordinal) {
      fn(*seat);
    }
  }
}

void Display::HideCursor(Seat& seat) {
  if (seat.pointer.wl_pointer) {
    wl_pointer_set_cursor(seat.pointer.wl_pointer, seat.pointer.serial, nullptr,
                          0, 0);
  }
}

bool Display::ShowCursor(Seat& seat, const std::string& kind) const {
  if (!seat.pointer.wl_pointer) {
    return true;
  }
  const char* const cursor_name = homescreen::CursorKindToXcursorName(kind);
  if (cursor_name == nullptr) {  // "none" -- hide the cursor.
    HideCursor(seat);
    return true;
  }
  const auto cursor = m_cursor_theme != nullptr
                          ? GetCursorOrFallback(m_cursor_theme, cursor_name)
                          : nullptr;
  if (cursor == nullptr) {
    IHS_DEBUG("Cursor [{}] not found", cursor_name);
    return false;
  }
  if (seat.cursor_surface == nullptr && m_compositor && m_shm) {
    seat.cursor_surface = wl_compositor_create_surface(m_compositor);
  }
  const auto cursor_buffer = wl_cursor_image_get_buffer(cursor->images[0]);
  if (!cursor_buffer || !seat.cursor_surface) {
    IHS_DEBUG("Failed to set cursor: Invalid Cursor Buffer");
    return false;
  }
  wl_pointer_set_cursor(seat.pointer.wl_pointer, seat.pointer.serial,
                        seat.cursor_surface,
                        static_cast<int32_t>(cursor->images[0]->hotspot_x),
                        static_cast<int32_t>(cursor->images[0]->hotspot_y));
  wl_surface_attach(seat.cursor_surface, cursor_buffer, 0, 0);
  wl_surface_damage(seat.cursor_surface, 0, 0,
                    static_cast<int32_t>(cursor->images[0]->width),
                    static_cast<int32_t>(cursor->images[0]->height));
  wl_surface_commit(seat.cursor_surface);
  return true;
}

bool Display::ActivateSystemCursor(const int32_t device,
                                   const std::string& kind) const {
  // Checked here, where the answer is wanted: whether the theme has a shape
  // for it. The theme is loaded once, while the registry is read.
  const char* const cursor_name = homescreen::CursorKindToXcursorName(kind);
  if (m_enable_cursor && cursor_name != nullptr &&
      (m_cursor_theme == nullptr ||
       GetCursorOrFallback(m_cursor_theme, cursor_name) == nullptr)) {
    IHS_DEBUG("Cursor [{}] not found", cursor_name);
    return false;
  }
  // Each seat's pointer has its own shape, recorded whether or not it takes
  // effect now, so RestoreCursor and ClearCustomCursor have one to go back to.
  OnReactor([this, device, kind]() {
    ForDeviceSeats(device, [this, &kind](Seat& seat) {
      seat.cursor_kind = kind;
      if (!m_enable_cursor) {
        HideCursor(seat);
        return;
      }
      // A cursor the application supplied outranks the framework's generic
      // shapes. Flutter's mouse tracker resolves a cursor for the region
      // under the pointer on every enter and sends
      // activateSystemCursor("basic"); left alone that overwrites the custom
      // buffer immediately after it is applied, so a custom cursor survives
      // only until the pointer next crosses into the surface.
      // ClearCustomCursor drops the flag before showing the shape, so
      // releasing one still works.
      if (!m_custom_cursor_active) {
        (void)ShowCursor(seat, kind);
      }
    });
  });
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
  (void)device;  // One custom cursor, shown on every seat's pointer.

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
  if (!m_shm || !m_compositor) {
    IHS_DEBUG("Custom cursor: no shm or compositor");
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

  // The seats are the reactor's; the new cursor is put up there, and only
  // then is the old one freed: a failure above leaves the cursor that was
  // working alone, and the compositor never draws from a freed buffer.
  OnReactor([this, pool, buffer, data, needed, width, height, hotspot_x,
             hotspot_y]() {
    wl_shm_pool* const old_pool = m_custom_cursor_pool;
    wl_buffer* const old_buffer = m_custom_cursor_buffer;
    void* const old_data = m_custom_cursor_data;
    const size_t old_size = m_custom_cursor_size;
    m_custom_cursor_pool = pool;
    m_custom_cursor_buffer = buffer;
    m_custom_cursor_data = data;
    m_custom_cursor_size = needed;
    m_custom_cursor_width = width;
    m_custom_cursor_height = height;
    m_custom_cursor_hotspot_x = hotspot_x;
    m_custom_cursor_hotspot_y = hotspot_y;
    m_custom_cursor_active = true;
    for (const auto& seat : m_all_seats) {
      RestoreCursor(*seat);
    }
    if (old_buffer) {
      wl_buffer_destroy(old_buffer);
    }
    if (old_pool) {
      wl_shm_pool_destroy(old_pool);
    }
    if (old_data) {
      munmap(old_data, old_size);
    }
  });
  return true;
}

void Display::ApplyCustomCursor(Seat& seat) const {
  if (!m_custom_cursor_buffer || !seat.pointer.wl_pointer) {
    return;
  }
  if (seat.cursor_surface == nullptr && m_compositor) {
    seat.cursor_surface = wl_compositor_create_surface(m_compositor);
  }
  if (seat.cursor_surface == nullptr) {
    return;
  }
  wl_pointer_set_cursor(seat.pointer.wl_pointer, seat.pointer.serial,
                        seat.cursor_surface, m_custom_cursor_hotspot_x,
                        m_custom_cursor_hotspot_y);
  wl_surface_attach(seat.cursor_surface, m_custom_cursor_buffer, 0, 0);
  wl_surface_damage(seat.cursor_surface, 0, 0, m_custom_cursor_width,
                    m_custom_cursor_height);
  wl_surface_commit(seat.cursor_surface);
}

void Display::RestoreCursor(Seat& seat) const {
  if (!seat.pointer.wl_pointer) {
    return;
  }
  if (!m_enable_cursor) {
    HideCursor(seat);
    return;
  }
  if (m_custom_cursor_active) {
    ApplyCustomCursor(seat);
    return;
  }
  // Not an error worth reporting: the shape is whatever the application last
  // asked for, and a theme that cannot supply it has already said so once.
  (void)ShowCursor(seat, seat.cursor_kind);
}

bool Display::ClearCustomCursor(const int32_t device) {
  OnReactor([this, device]() {
    if (!m_custom_cursor_active) {
      return;
    }
    m_custom_cursor_active = false;
    // Back to whatever the theme calls "basic" for the pointer it was
    // cleared for, which is where the cursor would have been had nothing set
    // a custom one; the others go back to their own shapes. The buffer goes
    // once no surface shows it.
    ForDeviceSeats(device, [](Seat& seat) { seat.cursor_kind = "basic"; });
    for (const auto& seat : m_all_seats) {
      RestoreCursor(*seat);
    }
    ReleaseCustomCursor();
  });
  return true;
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
