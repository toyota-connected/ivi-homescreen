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

#include "app.h"
#include "logging/logging.h"
#if BUILD_BACKEND_HEADLESS_VULKAN
#include "vk_export_bridge_loader.h"
#endif

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>

#include <unistd.h>

#include "config/common.h"

#if BUILD_BACKEND_DRM_KMS_EGL || BUILD_BACKEND_DRM_KMS_VULKAN
#include "display/drm_display.h"
#endif
#include "display/output_manager.h"
#include "display/output_provider.h"
#if BUILD_COMPOSITOR
#include "platform/homescreen/platform_views/platform_view_registry.h"
#endif
#include "main_loop_waker.h"
#include "timer.h"
#include "view/flutter_view.h"

#if BUILD_WATCHDOG
#include "watchdog/watchdog.h"
#endif

#include <chrono>

#include "asio/io_context.hpp"
#include "asio/posix/stream_descriptor.hpp"
#include "asio/post.hpp"
#include "asio/steady_timer.hpp"

#include "shutdown_flag.h"
#include "shutdown_guard.h"

// Process-wide shutdown flag. Declared in shutdown_flag.h and DEFINED here (in
// the shell library) rather than in main.cc so the library is self-contained:
// main.cc's signal handler clears it, and the reactor / legacy loop re-check it
// (woken via the MainLoopWaker eventfd).
volatile sig_atomic_t running = 1;

static bool shutdown_failed = false;

void RequestFailedShutdown() {
  shutdown_failed = true;
  RequestShutdown();
}

bool ShutdownFailed() {
  return shutdown_failed;
}

void RequestShutdown() {
  running = 0;
  shutdown_guard::Arm();
  MainLoopWaker::SignalWake();
}

#include "backend/backend_registry.h"
#include "backend/register_backends.h"

#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
#include "wayland/display.h"
#include "wayland/window.h"
#endif

namespace {

// Idle wakeup cadence when the loop has no periodic work pending. Acts as a
// liveness heartbeat / safety net in case a wake source is ever missed; the
// loop is normally woken on demand by MainLoopWaker.
constexpr int kIdleHeartbeatMs = 1000;

// The device-context key for a view: the set of views sharing one display.
// All Wayland views share the single compositor connection (device-less); each
// DRM GPU / drm-dumb device is its own context. The output layer (multiple
// connectors per GPU, multiple wl_outputs per connection) is resolved within a
// context, not here.
std::string ContextKey(const backend::BackendRegistry& reg,
                       const Configuration::Config& config) {
  const std::string key = ResolveKeyForConfig(reg, config);
  if (key.rfind("wayland-", 0) == 0) {
    return "wayland";
  }
  return key + "|" + config.view.drm_device.value_or("");
}

}  // namespace

namespace {

const char* EventName(const homescreen::OutputEvent event) {
  switch (event) {
    case homescreen::OutputEvent::kAdded:
      return "appeared";
    case homescreen::OutputEvent::kRemoved:
      return "disappeared";
    case homescreen::OutputEvent::kChanged:
      return "changed";
  }
  return "changed";
}

}  // namespace

// One display's outputs, reported to App with the display it happened on.
class App::OutputWatch final : public homescreen::IOutputListener {
 public:
  OutputWatch(App* app, IDisplay* display) : app_(app), display_(display) {}

  void OnOutputAdded(const homescreen::OutputInfo& output) override {
    app_->OnDisplayOutputsChanged(display_, homescreen::OutputEvent::kAdded,
                                  output);
  }
  void OnOutputRemoved(const homescreen::OutputInfo& output) override {
    app_->OnDisplayOutputsChanged(display_, homescreen::OutputEvent::kRemoved,
                                  output);
  }
  void OnOutputChanged(const homescreen::OutputInfo& output) override {
    app_->OnDisplayOutputsChanged(display_, homescreen::OutputEvent::kChanged,
                                  output);
  }

 private:
  App* app_;
  IDisplay* display_;
};

std::vector<std::shared_ptr<IDisplay>> App::BuildDisplays(
    const std::vector<Configuration::Config>& configs) {
  // App is self-contained: ensure the runtime registry has an active backend
  // (registering the compiled-in backends + resolving from configs on first
  // use, or respecting one main() set explicitly) before creating any display.
  // The active backend backs the first bundle and process-level queries; each
  // view independently resolves its own backend (ResolveKeyForConfig) below.
  if (configs.empty()) {
    // Legitimate under ENABLE_OSGI: a pure-bundle deployment starts with no
    // views and gains them through AddView. Resolving the active backend needs
    // a config to resolve from, so it is deferred to the first AddView rather
    // than guessed from an empty set.
    return {};
  }

  auto& reg = backend::BackendRegistry::Instance();
  if (!EnsureActiveBackend(reg, configs)) {
    ihs::log::critical("[App] no usable backend available; aborting");
    std::exit(EXIT_FAILURE);
  }

  // Group config indices by device-context, preserving first-seen order so the
  // primary bundle's display stays first (it backs process-level wiring).
  std::vector<std::string> order;
  std::unordered_map<std::string, std::vector<size_t>> groups;
  for (size_t i = 0; i < configs.size(); ++i) {
    const std::string ck = ContextKey(reg, configs[i]);
    auto it = groups.find(ck);
    if (it == groups.end()) {
      order.push_back(ck);
      groups.emplace(ck, std::vector<size_t>{i});
    } else {
      it->second.push_back(i);
    }
  }

  // Create one display per context from that context's configs (a group
  // member's backend descriptor owns the creation body), and record each view's
  // display so FlutterView is placed on the display for its (backend, device).
  std::vector<std::shared_ptr<IDisplay>> per_config(configs.size());
  for (const std::string& ck : order) {
    const std::vector<size_t>& members = groups[ck];
    std::vector<Configuration::Config> group_configs;
    group_configs.reserve(members.size());
    for (const size_t idx : members) {
      group_configs.push_back(configs[idx]);
    }
    const std::string key = ResolveKeyForConfig(reg, group_configs.front());
    const backend::BackendDescriptor* descriptor = reg.Resolve(key);
    if (descriptor == nullptr) {
      ihs::log::critical("[App] no backend resolved for context '{}'", ck);
      std::exit(EXIT_FAILURE);
    }
    auto display = descriptor->make_display(group_configs);
    if (display == nullptr) {
      // Still fatal here: this runs before anything is up, so there is nothing
      // to keep alive by continuing. AddView's copy of this recovers instead.
      ihs::log::critical("[App] could not create a display for context '{}'",
                         ck);
      std::exit(EXIT_FAILURE);
    }
    m_displays.push_back(display);
    // Remember which context this display serves so a view added later joins
    // it instead of creating a second display on the same device.
    m_display_by_context.emplace(ck, display);
    for (const size_t idx : members) {
      per_config[idx] = display;
    }
  }
  return per_config;
}

void App::WireReactor([[maybe_unused]] IDisplay& display) {
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  // The Wayland connection registers its display fd (and the keyboard repeat
  // timerfd) on the reactor. Multiple connections each register onto the same
  // primary_ioc_.
  if (auto* d = dynamic_cast<Display*>(&display)) {
    d->SetEventLoop(primary_ioc_);
    return;
  }
#endif

#if BUILD_BACKEND_DRM_KMS_EGL || BUILD_BACKEND_DRM_KMS_VULKAN
  // DRM hotplug uevents arrive on the session's own thread; installing the
  // reactor is what lets them be marshalled onto it before any listener is
  // attached.
  if (auto* d = dynamic_cast<DrmDisplay*>(&display)) {
    d->SetEventLoop(primary_ioc_);
    // An output a view drives on another card (#968) follows its connector
    // like one on this card does; only the card tells the two apart.
    d->SetOtherCardListener([this, d](const std::string& device,
                                      const homescreen::OutputEvent event,
                                      const homescreen::OutputInfo& output) {
      ihs::log::info("[App] output '{}' on {} {}", output.name, device,
                     EventName(event));
      for (const auto& view : m_views) {
        if (view && view->GetIDisplay() == d) {
          if (event == homescreen::OutputEvent::kRemoved) {
            view->OnAdditionalOutputRemoved(output.name, device);
          } else {
            view->OnAdditionalOutputChanged(output.name, device);
          }
        }
      }
    });
    // One that came back while its card could not be had (#1035).
    d->SetOtherCardRescanListener(
        [this, d](const std::string& device,
                  const std::vector<homescreen::OutputInfo>& outputs) {
          for (const auto& view : m_views) {
            if (!view || view->GetIDisplay() != d) {
              continue;
            }
            for (const auto& output : outputs) {
              if (output.connected) {
                view->BringBackAdditionalOutput(output.name, device);
              }
            }
          }
        });
    return;
  }
#endif
}

std::shared_ptr<IDisplay> App::DisplayForContext(
    const Configuration::Config& config) {
  auto& reg = backend::BackendRegistry::Instance();
  // When the App was constructed with no views, nothing has resolved the active
  // backend yet; this config is the first one that can.
  if (!EnsureActiveBackend(reg, {config})) {
    ihs::log::error("[App] no usable backend for this config");
    return nullptr;
  }
  const std::string ck = ContextKey(reg, config);
  if (const auto it = m_display_by_context.find(ck);
      it != m_display_by_context.end()) {
    return it->second;
  }

  const std::string key = ResolveKeyForConfig(reg, config);
  const backend::BackendDescriptor* descriptor = reg.Resolve(key);
  if (descriptor == nullptr) {
    // Not exit(): unlike the constructor path, this runs while a shell is
    // already up, and one bundle naming an unbuildable backend must not take
    // the running system down with it.
    ihs::log::error("[App] no backend resolved for context '{}'", ck);
    return nullptr;
  }
  auto display = descriptor->make_display({config});
  if (display == nullptr) {
    ihs::log::error("[App] could not create a display for context '{}'", ck);
    return nullptr;
  }
  m_displays.push_back(display);
  m_display_by_context.emplace(ck, display);
  return display;
}

void App::WatchDisplayOutputs(const std::shared_ptr<IDisplay>& display) {
  auto* provider = display->GetOutputProvider();
  if (provider == nullptr || !provider->SupportsHotplug()) {
    return;  // e.g. the software sink, and DRM until its monitor is wired
  }
  auto watch = std::make_unique<OutputWatch>(this, display.get());
  provider->SetOutputListener(watch.get());
  m_output_watches.push_back(std::move(watch));
  ihs::log::debug("[App] watching outputs on a display ({} live now)",
                  provider->EnumerateOutputs().size());
}

std::string App::NameForView(const Configuration::Config& config) const {
  // The bundle's own directory, which is what a person configuring the shell
  // named it, so an outside reader recognizes it. A bundle laid out as
  // <app>/bundle would be called "bundle" and say nothing, so that one name
  // defers to the directory holding it.
  std::filesystem::path path = config.view.bundle_path;
  while (!path.empty() && (path.filename() == "bundle" ||
                           path.filename() == "." || path.filename() == "/")) {
    path = path.parent_path();
  }
  std::string base = path.filename().string();
  if (base.empty()) {
    base = "view";
  }

  // Unique among live views, because the name addresses one: a repeated name
  // would leave two trees indistinguishable to anything naming them, which is
  // the failure the whole addressing scheme exists to prevent. Two instances of
  // one bundle is an ordinary arrangement -- the same application on two
  // displays -- so this disambiguates rather than refusing.
  const auto taken = [this](const std::string& candidate) {
    return std::any_of(m_views.begin(), m_views.end(),
                       [&candidate](const std::unique_ptr<FlutterView>& v) {
                         return v->GetName() == candidate;
                       });
  };
  if (!taken(base)) {
    return base;
  }
  // Suffixed from the index rather than a counter, so a name is stable for a
  // given view rather than depending on what started before it.
  for (size_t n = m_views.size();; n++) {
    std::string candidate = base + "-" + std::to_string(n);
    if (!taken(candidate)) {
      return candidate;
    }
  }
}

FlutterView* App::AddView(const Configuration::Config& config) {
  const size_t display_count_before = m_displays.size();
  auto display = DisplayForContext(config);
  if (display == nullptr) {
    return nullptr;
  }
  // Wire a newly created display up before building the view on it, not after.
  // The view may fail to initialize, and the display outlives that failure --
  // it stays in m_display_by_context for the next view on the same
  // device-context. Watching and starting it only on the success path would
  // leave it registered but never pumping, and the next view would reuse it
  // seeing display_is_new == false and never start it either.
  if (m_displays.size() != display_count_before) {
    // Wire the reactor before watching or starting: StartEvents constructs the
    // asio descriptors over it, and the constructor's wiring pass is long past.
    WireReactor(*display);
    WatchDisplayOutputs(display);
    // The constructor's StartEvents pass has already run by the time anything
    // calls AddView after Run(); a display created now has to be started here
    // or it would never pump.
    if (m_displays_started) {
      display->StartEvents();
    }
  }

  // Index continues the constructor's sequence: it is the engine index that
  // shows up in the logs, and a duplicate would make two engines
  // indistinguishable there.
  auto view = std::make_unique<FlutterView>(config, m_views.size(),
                                            NameForView(config), display);
  // Initialize() runs the engine. Doing it here, one view at a time, is the
  // whole point of this entry point.
  //
  // A failure is this view's alone. Dropping the unique_ptr tears it back down
  // and leaves every other view untouched -- which is what lets a bundle name a
  // connector that is not plugged in without taking the cluster beside it down.
  if (!view->Initialize()) {
    ihs::log::error("[App] view {} failed to initialize", m_views.size());
    return nullptr;
  }
  m_views.emplace_back(std::move(view));
  return m_views.back().get();
}

bool App::RemoveView(FlutterView* view) {
  const auto it = std::find_if(m_views.begin(), m_views.end(),
                               [view](const std::unique_ptr<FlutterView>& v) {
                                 return v.get() == view;
                               });
  if (it == m_views.end()) {
    return false;
  }
  // The display is left in place: it may still serve other views, and it is
  // owned by m_displays / m_display_by_context, not by the view.
  m_views.erase(it);
  return true;
}

App::App(const std::vector<Configuration::Config>& configs) {
  IHS_DEBUG("+App::App");
  if (!configs.empty()) {
    // Process-wide, so the first config's [global] decides.
    const auto& mp = configs.front().memory_pressure;
    std::vector<std::string> errors;
    memory_pressure_config_ = homescreen::MemoryPressureConfigFrom(
        mp.mode, mp.stall_ms, mp.window_ms, mp.available_percent, &errors);
    for (const auto& e : errors) {
      ihs::log::error("[memory] {}", e);
    }
  }
  // One display per device-context; view_display[i] is the display config i
  // runs on (views sharing a context share a display).
  const std::vector<std::shared_ptr<IDisplay>> view_display =
      BuildDisplays(configs);
// AGL Shell needs a Wayland backend — its WaylandWindow / Display
// usage is meaningless on DRM / software. ENABLE_AGL_SHELL_CLIENT
// defaults ON regardless of backend, so combine with a Wayland-backend
// gate here.
#if ENABLE_AGL_SHELL_CLIENT && \
    (BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN)
  bool found_view_with_bg = false;
#endif

  size_t index = 0;
  m_views.reserve(configs.size());
  for (auto const& cfg : configs) {
    // m_views grows as this loop runs, so each name is checked against the
    // views already built -- the same rule AddView applies later.
    auto view = std::make_unique<FlutterView>(cfg, index, NameForView(cfg),
                                              view_display[index]);
    if (!view->Initialize()) {
      // Fatal on this path only: the constructor runs before anything is up, so
      // there is no running system for a failed view to spare.
      ihs::log::critical("[App] view {} failed to initialize; aborting", index);
      std::exit(EXIT_FAILURE);
    }
    m_views.emplace_back(std::move(view));
    index++;

// AGL Shell needs a Wayland backend — its WaylandWindow / Display
// usage is meaningless on DRM / software. ENABLE_AGL_SHELL_CLIENT
// defaults ON regardless of backend, so combine with a Wayland-backend
// gate here.
#if ENABLE_AGL_SHELL_CLIENT && \
    (BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN)
    if (WaylandWindow::get_window_type(cfg.view.window_type) ==
        WaylandWindow::WINDOW_BG) {
      found_view_with_bg = true;
    }
#endif
  }

// AGL Shell needs a Wayland backend — its WaylandWindow / Display
// usage is meaningless on DRM / software. ENABLE_AGL_SHELL_CLIENT
// defaults ON regardless of backend, so combine with a Wayland-backend
// gate here.
#if ENABLE_AGL_SHELL_CLIENT && \
    (BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN)
  // check that if we had a BG type and issue a ready() request for it,
  // otherwise we're going to assume that this is a NORMAL/REGULAR application.
  // OnClientReady maps to agl_shell.ready() on AglShell and is a no-op on the
  // other shells. Null-check the cast: in a multi-backend binary the active
  // display may be DRM/software (not a Wayland Display).
  if (found_view_with_bg) {
    for (const auto& display : m_displays) {
      if (auto* d = dynamic_cast<Display*>(display.get())) {
        d->ActiveShell().OnClientReady();
      }
    }
  }
#endif

#if BUILD_WATCHDOG
  Watchdog::getInstance().start(WATCHDOG_SOURCE_MAIN_THREAD);
  Watchdog::getInstance().start(WATCHDOG_SOURCE_RENDER_THREAD);
  next_pet_ = std::chrono::steady_clock::now();
#endif

  // Wire the App-owned shared reactor onto every display before any of them
  // arms an event source.
  for (const auto& display : m_displays) {
    WireReactor(*display);
  }

  // Watch outputs before the event sources start, so nothing announced in the
  // first burst is missed. Views already exist above, so the first re-resolve
  // compares against a real binding and finds nothing to do -- which is the
  // correct answer at startup, not a special case.
  for (const auto& display : m_displays) {
    WatchDisplayOutputs(display);
  }

  for (const auto& display : m_displays) {
    display->StartEvents();
  }
  // Anything AddView creates from here on has to start its own display.
  m_displays_started = true;

#if BUILD_BACKEND_HEADLESS_VULKAN
  // Bring up the in-process ihs-vk-export bridge last: the headless-vulkan
  // backend registered its export API during display/view construction above,
  // so the module's dlsym(RTLD_DEFAULT) now resolves to a live backend. Inert
  // unless IVI_VK_BRIDGE_SO is set.
  vk_export_bridge_ = std::make_unique<ihs::VkExportBridgeLoader>();
#endif

  IHS_DEBUG("-App::App");
}

App::~App() {
#if BUILD_BACKEND_HEADLESS_VULKAN
  // Stop and unload the bridge before anything else: this clears the backend's
  // raster-thread frame listener and joins the module's IO thread while the
  // backend (owned by the views/displays below) is still alive.
  vk_export_bridge_.reset();
#endif
  // Unhook before the displays stop: a watch points at App, and a late event
  // must not reach a half-destroyed one.
  for (const auto& display : m_displays) {
    if (auto* provider = display->GetOutputProvider()) {
      provider->SetOutputListener(nullptr);
    }
  }
  m_output_watches.clear();

  for (const auto& display : m_displays) {
    display->StopEvents();
  }
#if BUILD_WATCHDOG
  Watchdog::getInstance().stop(WATCHDOG_SOURCE_RENDER_THREAD);
  Watchdog::getInstance().stop(WATCHDOG_SOURCE_MAIN_THREAD);
#endif
}

void App::RenegotiateView(const FlutterView* view) {
#if !BUILD_COMPOSITOR
  // Platform views are a BUILD_COMPOSITOR feature; with it off there is no
  // registry and no plugin to notify. The transition is still detected and
  // logged above -- that part is not compositor-specific.
  ihs::log::debug(
      "[App] view {}: platform views are not built; nothing to notify",
      view->GetIndex());
#else
  // Hop to the platform thread: this is called from the reactor, and the
  // registry is platform-thread-only. Capturing the view raw is safe because
  // App owns every view and tears the watches down before the views go.
  const bool posted = view->PostToPlatformThread([view] {
    auto* registry = view->GetPlatformViewRegistry();
    if (registry == nullptr) {
      return;
    }
    // Per view, not RenegotiateAll(): a second view on another output of the
    // same display has not moved and must not be told it has.
    const auto ids = registry->InstanceIds();
    size_t notified = 0;
    for (const int32_t id : ids) {
      notified += registry->Renegotiate(id) ? 1 : 0;
    }
    ihs::log::debug("[App] view {}: renegotiated {}/{} platform view(s)",
                    view->GetIndex(), notified, ids.size());
  });
  if (!posted) {
    ihs::log::debug("[App] view {} has no running engine; nothing to notify",
                    view->GetIndex());
  }
#endif
}

void App::ApplyOnDisconnect(FlutterView* view) {
  const auto policy = view->GetConfig().view.output.on_disconnect;
  if (policy == homescreen::OutputMatch::OnDisconnect::kTeardown) {
    // kTeardown means free the engine, which means destroying and later
    // rebuilding the view. Nothing does that yet, and quietly suspending
    // instead while reporting nothing would make the config look honored.
    ihs::log::warn(
        "[App] view {}: on_disconnect = teardown is not implemented; "
        "suspending instead (the engine stays resident)",
        view->GetIndex());
  }
  view->Suspend();
}

void App::OnDisplayOutputsChanged(IDisplay* display,
                                  const homescreen::OutputEvent event,
                                  const homescreen::OutputInfo& output) {
  const std::string_view output_name = output.name;
  const homescreen::OutputRef changed{output.name, output.handle};
#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  const auto family = dynamic_cast<Display*>(display) != nullptr
                          ? homescreen::BackendFamily::kWayland
                          : homescreen::BackendFamily::kDrm;
#else
  const auto family = homescreen::BackendFamily::kDrm;
#endif

#if BUILD_BACKEND_WAYLAND_EGL || BUILD_BACKEND_WAYLAND_VULKAN
  // An added view's window comes and goes with its output (#963). Posted:
  // this runs inside Wayland dispatch, and making a window waits for its
  // configure. The view is looked up again then, in case it went meanwhile.
  if (family == homescreen::BackendFamily::kWayland) {
    asio::post(primary_ioc_, [this, display] {
      for (const auto& view : m_views) {
        if (view && view->GetIDisplay() == display) {
          view->SyncAddedViews();
        }
      }
    });
  }
#endif

  for (const auto& view : m_views) {
    if (!view || view->GetIDisplay() != display) {
      continue;
    }
    // An output the view's engine drives as an extra view is not the one it
    // is bound to, so the transition below reads kNone for it; its mode is
    // the backend's to re-pick (#856). Back after an unplug counts too: it
    // may return at a different mode.
    // Gone, it stops being presented to until it is back (#1009).
    if (event == homescreen::OutputEvent::kRemoved) {
      view->OnAdditionalOutputRemoved(output_name);
    } else {
      view->OnAdditionalOutputChanged(output_name);
    }
    const std::optional<homescreen::OutputRef> current = view->BoundOutputRef();
    const homescreen::OutputResolution wanted =
        homescreen::OutputManager::ResolveForViewDetailed(view->GetConfig(),
                                                          display, family);
    const homescreen::OutputTransition transition =
        homescreen::ClassifyOutputTransition(current, wanted, event, changed);
    if (transition == homescreen::OutputTransition::kNone) {
      continue;
    }

    const char* what = "was reconfigured";
    switch (transition) {
      case homescreen::OutputTransition::kMoved:
        what = "belongs on a different output";
        view->Resume();
        break;
      case homescreen::OutputTransition::kAppeared:
        what = "has an output to bind to";
        // Its output is back, so undo the park. The view is not moved onto it
        // here -- that needs the rebind path -- but a parked view must not
        // stay parked once the display it was waiting for is present.
        view->NoteOutputReturned();
        // It may be another monitor, at another mode.
        view->OnOutputReconfigured();
        view->Resume();
        break;
      case homescreen::OutputTransition::kLost:
        what = "lost its output";
        // Forget the placement now that it is gone, so the same output coming
        // back reads as an arrival rather than as "already there".
        view->NoteOutputLost();
        ApplyOnDisconnect(view.get());
        break;
      case homescreen::OutputTransition::kReconfigured:
        // The output a view is on changed its mode. Ask the backend to
        // re-resolve. Only re-report metadata when something actually moved --
        // a reconfigure that leaves our mode alone is common (#765).
        if (view->OnOutputReconfigured()) {
          view->UpdateDisplayMetadata();
        }
        break;
      case homescreen::OutputTransition::kNone:
        break;
    }
    // States the transition only. What is done about it varies by build and
    // by whether the view has any platform views, so RenegotiateView reports
    // that itself rather than being announced for in advance.
    ihs::log::info("[App] output '{}' {}: view {} {} (on '{}', wants '{}')",
                   output_name, EventName(event), view->GetIndex(), what,
                   current ? current->name : "-",
                   wanted.bound() ? wanted.name : "-");

    // The engine was last told this view's display metadata for the output it
    // started on, so re-send it where the transition changes which output that
    // is (#760). Wayland's figures move with the surface; the DRM backends
    // re-send the mode they picked at bring-up until #765 makes them
    // re-resolve it. Not kLost -- there is nothing to describe while the view
    // is parked -- and not a same-connector reconfigure, which is #765.
    if (transition == homescreen::OutputTransition::kMoved ||
        transition == homescreen::OutputTransition::kAppeared) {
      view->UpdateDisplayMetadata();
    }

    // Tell the plugins their grant is stale. Parking a view whose output went
    // away is handled above, by ApplyOnDisconnect; what is still missing is
    // moving a view onto a different output, which needs a rebind path.
    RenegotiateView(view.get());
  }
}

bool App::AnyHasRepeatTimer() const {
  return std::any_of(
      m_displays.begin(), m_displays.end(),
      [](const auto& display) { return display->HasRepeatTimer(); });
}

double App::MaxRefreshRate() const {
  double hz = 0.0;
  for (const auto& display : m_displays) {
    const double r = display->GetMaxRefreshRate();
    if (r > hz) {
      hz = r;
    }
  }
  return hz;
}

int App::Loop() const {
  const auto start_time =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count();

  for (auto const& view : m_views) {
    view->RunTasks();
  }

  if (AnyHasRepeatTimer())
    EventTimer::wait_event();

#if BUILD_WATCHDOG
  Watchdog::getInstance().pet(WATCHDOG_SOURCE_MAIN_THREAD);

  // Schedule RenderThread pet via callback
  if (next_pet_ <= std::chrono::steady_clock::now()) {
    for (auto const& view : m_views) {
      view->PetWatchdogViaCallback();
    }
    uint64_t interval = Watchdog::getInstance().getTimeoutMs() / 2;
    next_pet_ =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(interval);
  }
#endif

  // Frame production is driven entirely by each backend's own vsync source
  // (wp_presentation feedback, KMS vblank, …) on a separate thread — App::Loop
  // does not render. Its only periodic duties are pumping the Wayland
  // key-repeat timer and any compositor-surface plugins. When neither is
  // active the loop has nothing to do until an input thread coalesces a
  // pointer event (or shutdown is requested), so it blocks on the waker
  // instead of spinning at the refresh rate — letting the CPU reach deep
  // idle on a static screen.
  bool needs_periodic = AnyHasRepeatTimer();
  for (auto const& view : m_views) {
    if (view->NeedsPeriodicPump()) {
      needs_periodic = true;
      break;
    }
  }

  int timeout_ms;
  if (needs_periodic) {
    // Pace at the display refresh rate, minus the work already done this
    // iteration. Some compositors advertise refresh=0 for virtual outputs;
    // fall back to 60 Hz so the timeout stays finite.
    const auto end_time =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    const auto elapsed = end_time - start_time;
    const double refresh_hz = MaxRefreshRate();
    const double frame_time =
        refresh_hz > 0.0 ? 1000.0 / refresh_hz : 1000.0 / 60.0;
    const double remaining = frame_time - static_cast<double>(elapsed);
    timeout_ms = remaining > 0.0 ? static_cast<int>(remaining) : 0;
  } else {
    // Idle: block until woken by input or shutdown. The finite heartbeat
    // (rather than an infinite block) bounds the cost of any wake source we
    // might have missed to one extra wakeup per second — a self-healing
    // safety net that still cuts idle wakeups by ~98% versus per-frame.
    timeout_ms = kIdleHeartbeatMs;
  }

  MainLoopWaker::instance().Wait(timeout_ms);

  return 0;
}

void App::NotifyLowMemory(const std::string& why) const {
  size_t told = 0;
  for (auto const& view : m_views) {
    if (view->NotifyLowMemory()) {
      ++told;
    }
  }
  ihs::log::warn("[memory] low on memory ({}): told {} of {} engine(s)", why,
                 told, m_views.size());
}

int App::Run() {
  // The shared reactor is owned by App and drives every backend. Reactor
  // backends (Wayland) armed their display fds onto it in the ctor
  // (SetEventLoop
  // + StartEvents); self-driving backends (DRM, software) run their own
  // seat/flip threads, so for them the reactor only services the refresh-rate
  // pump (periodic RunTasks) and the shutdown/wake eventfd — the same duties
  // the legacy per-iteration loop carried.
  asio::io_context& ioc = primary_ioc_;

  // Refresh-rate frame interval (fallback 60 Hz for virtual outputs that
  // advertise refresh=0).
  auto frame_interval = [this]() -> std::chrono::nanoseconds {
    const double hz = MaxRefreshRate();
    const double ms = hz > 0.0 ? 1000.0 / hz : 1000.0 / 60.0;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double, std::milli>(ms));
  };
  auto needs_periodic = [this]() {
    for (auto const& view : m_views) {
      if (view->NeedsPeriodicPump()) {
        return true;
      }
    }
    return false;
  };
  // One unit of main-thread work: pump compositor-surface plugins and flush
  // coalesced pointer events, then pet the watchdog. Frame production itself is
  // driven by the backend's own vsync source on a separate thread.
  auto service = [this]() {
    for (auto const& view : m_views) {
      view->RunTasks();
    }
#if BUILD_WATCHDOG
    Watchdog::getInstance().pet(WATCHDOG_SOURCE_MAIN_THREAD);
#endif
  };

  // Recurring pump timer: re-arms at the refresh rate only while a view needs
  // periodic servicing; otherwise the reactor idles until the next fd event.
  asio::steady_timer pump(ioc);
  bool pump_armed = false;
  std::function<void(const std::error_code&)> on_pump;
  std::function<void()> arm_pump = [&]() {
    if (pump_armed) {
      return;
    }
    pump_armed = true;
    pump.expires_after(frame_interval());
    pump.async_wait(on_pump);
  };
  on_pump = [&](const std::error_code& ec) {
    pump_armed = false;
    if (ec) {
      return;  // canceled
    }
    service();
    if (needs_periodic()) {
      arm_pump();
    }
  };

#if BUILD_WATCHDOG
  // Watchdog heartbeat: pet the main-thread source on its own cadence so the
  // reactor's idle gaps (no input, needs_periodic=false) never exceed the
  // watchdog timeout. Fires every intervalMs/2, matching the watchdog service
  // check period.
  asio::steady_timer wd_timer(ioc);
  std::function<void(const std::error_code&)> on_wd_timer;
  std::function<void()> arm_wd_timer = [&]() {
    wd_timer.expires_after(
        std::chrono::milliseconds(Watchdog::getInstance().getTimeoutMs() / 2));
    wd_timer.async_wait(on_wd_timer);
  };
  on_wd_timer = [&](const std::error_code& ec) {
    if (ec) {
      return;  // canceled
    }

    // Pet the dogs
    Watchdog::getInstance().pet(WATCHDOG_SOURCE_MAIN_THREAD);
    for (auto const& view : m_views) {
      view->PetWatchdogViaCallback();
    }

    arm_wd_timer();
  };
  arm_wd_timer();
#endif

  // Shutdown + on-demand wake: the MainLoopWaker eventfd is written by the
  // signal handler (shutdown) and by Engine input coalescing / view requests
  // (a task needs pumping while otherwise idle). Registered non-owning — the
  // eventfd belongs to the MainLoopWaker singleton, so release() it on exit.
  asio::posix::stream_descriptor waker(ioc, MainLoopWaker::instance().fd());
  std::function<void(const std::error_code&)> on_wake;
  std::function<void()> arm_wake = [&]() {
    waker.async_wait(asio::posix::stream_descriptor::wait_read, on_wake);
  };
  on_wake = [&](const std::error_code& ec) {
    if (ec) {
      return;  // canceled
    }
    // Drain the eventfd counter.
    uint64_t drained = 0;
    while (::read(waker.native_handle(), &drained, sizeof(drained)) ==
           static_cast<ssize_t>(sizeof(drained))) {
    }
    if (!running) {
      // App owns the reactor: release the work guard and stop it so run()
      // returns. Each Display detaches its own fds in StopEvents() / ~Display.
      primary_work_.reset();
      primary_ioc_.stop();
      return;  // do not re-arm
    }
    service();
    if (needs_periodic()) {
      arm_pump();
    }
    arm_wake();
  };

  // Initial servicing + arm the watches, then block the main thread on the
  // reactor until shutdown stops it.
  asio::post(ioc, [&]() {
    service();
    if (needs_periodic()) {
      arm_pump();
    }
  });
  arm_wake();

  // Off by default: no monitor, so nothing opened, armed or logged.
  if (memory_pressure_config_.mode != homescreen::MemoryPressureMode::kOff) {
    memory_pressure_ = std::make_unique<homescreen::MemoryPressureMonitor>(
        ioc, memory_pressure_config_,
        [this](const std::string& why) { NotifyLowMemory(why); });
    memory_pressure_->Start();
  }

  primary_ioc_.run();

  memory_pressure_.reset();

  // Detach from the shared eventfd so asio does not close it.
  std::error_code ec;
  waker.cancel(ec);
  waker.release();
  return 0;
}
