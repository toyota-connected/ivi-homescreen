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

#include <pthread.h>
#include <sched.h>
#include <filesystem>
#include <string_view>
#include <utility>
#include <vector>

#include "logging/log_chunk.h"
#include "logging/logging.h"
#include "profiling/pv_latency.h"

#include <asio/post.hpp>

#include <dlfcn.h>
#include <cassert>

#include "cache_dir.h"
#include "config/common.h"
#include "engine.h"
#include "view/display_metadata.h"
#include "vsync/frame_clock.h"
#if BUILD_ACCESSIBILITY && BUILD_MCP
#include "ihs/ihs_mcp_registry.h"
#include "ihs/ihs_mcp_semantics.h"
#include "ihs/ihs_mcp_transport.h"
#endif

#if BUILD_ACCESSIBILITY
#include "ihs/ihs_semantics_host.h"
#include "shell/accessibility/semantics_action_args.h"
#include "shell/accessibility/semantics_publisher.h"
#endif
#include "hexdump.h"
#include "logging/logger.hpp"
#if BUILD_WATCHDOG
#include "watchdog/watchdog.h"
#endif
#include "main_loop_waker.h"
#include "system_locales.h"
#include "utils.h"

#if BUILD_BACKEND_DRM_KMS_EGL
#include "backend/drm_kms_egl/drm_backend.h"
#include "shell/platform/homescreen/flutter_desktop_engine_state.h"
#elif BUILD_BACKEND_DRM_KMS_VULKAN
// The Vulkan DRM backend reuses the DRM engine-state path but not the EGL
// backend header (which pulls in EGL/GL). Only the engine-state type is
// needed here.
#include "shell/platform/homescreen/flutter_desktop_engine_state.h"
#endif

extern void EngineOnFlutterPlatformMessage(
    const FlutterPlatformMessage* engine_message,
    void* user_data);

namespace {

// Wired into FlutterCustomTaskRunners.thread_priority_setter. Flutter
// calls this from each of its internal threads (raster, UI, IO) on
// thread startup, AND from the platform thread hosting the embedder-
// provided task runner — so we can target the threads that actually
// need to hit vblank deadlines (raster, display, platform-runner host)
// without touching DrmSession / DrmSeat / other infrastructure.
//
// Gated by IVI_DRM_RT (set to anything non-empty to enable). Default
// off because a SCHED_FIFO thread that spins is unrecoverable without
// a hard reset — dev-time safety. Once the code earns trust, flip the
// default by changing the env check.
//
// Requires CAP_SYS_NICE for the SCHED_FIFO paths. Grant it once on
// the binary:
//
//   sudo setcap cap_sys_nice=eip <binary>
//
// Without the capability pthread_setschedparam returns EPERM and the
// thread silently stays at SCHED_OTHER nice 0. Read the README if
// your IVI_DRM_RT flag isn't visibly helping.
extern "C" void EngineThreadPrioritySetter(FlutterThreadPriority prio) {
  static const bool enabled = std::getenv("IVI_DRM_RT") != nullptr;
  if (!enabled) {
    return;
  }
  struct sched_param p{};
  switch (prio) {
    case kRaster:
      // Builds frames + calls present_layers. Misses vblank → dropped
      // frame. Highest of our RT prios so it preempts the display
      // thread if they ever contend.
      //
      // Why prio 2 specifically — testing at prio 10 regressed 240Hz
      // cadence from 98% to 41% on amdgpu: raster preempted the
      // GPU-fence completion kthreads it was waiting on, so glFinish
      // spun on a fence that couldn't fire. Prio 2 lets ksoftirqd and
      // amdgpu kthreads (typically lower-RT or SCHED_OTHER) preempt
      // us, which is exactly what we want during glFinish.
      p.sched_priority = 2;
      pthread_setschedparam(pthread_self(), SCHED_FIFO, &p);
      break;
    case kDisplay:
      // UI / Dart thread. RT-class but one prio below raster.
      p.sched_priority = 1;
      pthread_setschedparam(pthread_self(), SCHED_FIFO, &p);
      break;
    case kBackground:
      // Cleanup / async work. SCHED_BATCH tells the kernel "don't
      // pick me for interactive responsiveness." No privilege needed.
      pthread_setschedparam(pthread_self(), SCHED_BATCH, &p);
      break;
    case kNormal:
    default:
      // Leave at SCHED_OTHER nice 0.
      break;
  }
}

}  // namespace

Engine::Engine(FlutterView* view,
               const size_t index,
               std::string view_name,
               const std::vector<const char*>& command_line_args_c,
               const std::vector<const char*>& dart_entrypoint_args_c,
               const std::string& bundle_path,
               const int32_t accessibility_features,
               const bool merge_render_platform,
               const bool enable_mcp,
               std::vector<std::string> mcp_allowed_tools,
               const bool mcp_tools_narrowed,
               const bool jit_release)
    : m_index(index),
      m_bundle_name(std::filesystem::path(bundle_path).filename().string()),
      m_view_name(std::move(view_name)),
      m_running(false),
      m_backend(view->GetBackend()),
      m_view(view),
      m_cache_dir(GetCacheDir(index)),
      m_prev_height(0),
      m_prev_width(0),
      m_prev_pixel_ratio(1.0),
      m_accessibility_features(accessibility_features),
      m_enable_mcp(enable_mcp),
      m_mcp_allowed_tools(std::move(mcp_allowed_tools)),
      m_mcp_tools_narrowed(mcp_tools_narrowed),
      m_flutter_engine(nullptr) {
  IHS_TRACE("({}) +Engine::Engine", m_index);

  m_args.struct_size = sizeof(FlutterProjectArgs);
  m_args.command_line_argc = static_cast<int>(command_line_args_c.size());
  m_args.command_line_argv = command_line_args_c.data();
  m_args.dart_entrypoint_argc = static_cast<int>(dart_entrypoint_args_c.size());
  m_args.dart_entrypoint_argv = dart_entrypoint_args_c.data();
  m_args.platform_message_callback = OnFlutterPlatformMessage;
  // An unusable cache directory means no path at all: the engine treats a null
  // persistent_cache_path as "do not persist", which is the correct degrade for
  // an optimization. A directory we can read but not write is handed over with
  // the read-only flag the field exists for -- that is a cache warmed at build
  // time and shipped in the image.
  m_args.persistent_cache_path =
      m_cache_dir.usable() ? m_cache_dir.path.c_str() : nullptr;
  m_args.is_persistent_cache_read_only =
      m_cache_dir.state == ihs::CacheDirState::kReadOnly;
  m_args.log_message_callback = onLogMessageCallback;
#if BUILD_ACCESSIBILITY
  m_args.update_semantics_callback2 = onSemanticsUpdateCallback;
#endif
  m_args.log_tag = "flutter";

  // Optional per-backend vsync_callback. nullptr (the default for
  // wayland_egl / wayland_vulkan) leaves the field unset
  // and Flutter falls back to its internal wall-clock scheduler.
  // DrmBackend overrides this to deliver vblank-locked OnVsync via
  // DRM PAGE_FLIP_EVENT (env-gated by IVI_DRM_VSYNC; set to 0 to
  // force wall-clock pacing for diagnostics).
  if (auto* vsync_cb = m_backend->GetVsyncCallback(); vsync_cb != nullptr) {
    m_args.vsync_callback = vsync_cb;
  }

  /// Task Runner
  m_platform_task_runner =
      std::make_shared<TaskRunner>("Platform", m_flutter_engine);

  // Touch events
  m_pointer_events.clear();
  m_pointer_events.reserve(kMaxPointerEvent);

  ///
  /// libflutter_engine.so loading
  ///
  if (bundle_path.empty()) {
    ihs::log::critical("Specify bundle folder using --b= option");
    exit(EXIT_FAILURE);
  }

  // Engine selection: a bundle-local engine overrides the system engine.
  // Overall precedence: preloaded > bundle > linker search (DT_RUNPATH,
  // LD_LIBRARY_PATH, ld.so.cache). The latter two are selected here; a
  // preloaded engine is detected inside Load() and wins over both.
  std::filesystem::path engine_file_path(bundle_path);
  engine_file_path /= kBundleEngine;
  if (std::filesystem::exists(engine_file_path)) {
    IHS_DEBUG("({}) libflutter_engine.so: {}", m_index,
              engine_file_path.c_str());
  } else {
    engine_file_path = kSystemEngine;
  }

  // One-shot per process: the first view binds the engine. Load() fails on
  // dlopen error, a missing required export, or a prior view having bound a
  // different path — each cause is already logged at critical/error by the
  // loader itself.
  if (!LibFlutterEngine::Load(engine_file_path.c_str())) {
    ihs::log::critical("({}) unable to load flutter engine: {}", m_index,
                       engine_file_path.c_str());
    exit(EXIT_FAILURE);
  }

  ///
  /// flutter_assets folder
  ///

  m_assets_path = bundle_path;
  m_assets_path /= kBundleFlutterAssets;
  IHS_DEBUG("({}) flutter_assets: {}", m_index, m_assets_path.c_str());
  m_args.assets_path = m_assets_path.c_str();

  ///
  /// icudtl.dat file
  ///
  m_icu_data_path = bundle_path;
  m_icu_data_path /= kBundleIcudtl;
  if (!exists(m_icu_data_path)) {
    m_icu_data_path = kPathPrefix;
    m_icu_data_path /= kSystemIcudtl;
  }
  if (!exists(m_icu_data_path)) {
    ihs::log::critical("({}) {} is not present.", m_index,
                       m_icu_data_path.c_str());
    assert(false);
  }
  IHS_DEBUG("({}) icudtl.dat: {}", m_index, m_icu_data_path.c_str());
  m_args.icu_data_path = m_icu_data_path.c_str();

  ///
  /// AOT loading
  ///
  if (LibFlutterEngine->RunsAOTCompiledDartCode()) {
    if (jit_release) {
      ihs::log::warn(
          "({}) [view.engine] runtime_mode = \"jit_release\" does not apply: "
          "this engine runs AOT code",
          m_index);
    }
    m_args.aot_data = nullptr;
    m_aot_data = LoadAotData(bundle_path);
    if (m_aot_data) {
      m_args.aot_data = m_aot_data;
    }
  } else {
    // The engine cannot say which JIT build it is; the config did (#977).
    ihs::log::info("({}) Runtime={}", m_index,
                   jit_release ? "jit_release" : "debug");
    std::filesystem::path kernel_snapshot = m_assets_path;
    kernel_snapshot /= "kernel_blob.bin";
    if (!exists(kernel_snapshot)) {
      ihs::log::critical("({}) {} missing Flutter Kernel\0", m_index,
                         kernel_snapshot.c_str());
      exit(EXIT_FAILURE);
    }
  }

  /// Configure task runner interop
  m_platform_task_runner_description = {};
  m_platform_task_runner_description.struct_size =
      sizeof(FlutterTaskRunnerDescription);
  m_platform_task_runner_description.user_data = this;
  m_platform_task_runner_description.runs_task_on_current_thread_callback =
      [](void* context) -> bool {
    const auto engine = static_cast<Engine*>(context);
    return engine->m_platform_task_runner->IsThreadEqual(pthread_self());
  };
  m_platform_task_runner_description.post_task_callback =
      [](const FlutterTask task, const uint64_t target_time,
         void* context) -> void {
    const auto engine = static_cast<Engine*>(context);
    engine->m_platform_task_runner->QueueFlutterTask(
        engine->m_index, target_time, task, context);
  };

  m_custom_task_runners = {};
  m_custom_task_runners.struct_size = sizeof(FlutterCustomTaskRunners);
  m_custom_task_runners.platform_task_runner =
      &m_platform_task_runner_description;

  // Optionally run the raster thread on the platform thread: a render task
  // runner whose identifier matches the platform one makes the engine collapse
  // them (embedder_thread_host identifier equality), so the rasterizer + GL /
  // compositor callbacks run on the platform thread. UI and IO stay separate.
  // The present path must stay non-blocking on the platform thread for this to
  // be safe (an independent per-card flip reader delivers completion).
  m_merge_render_platform = merge_render_platform;
  if (m_merge_render_platform) {
    constexpr size_t kMergedRunnerId = 1;
    m_platform_task_runner_description.identifier = kMergedRunnerId;
    m_render_task_runner_description = m_platform_task_runner_description;
    m_custom_task_runners.render_task_runner =
        &m_render_task_runner_description;
    ihs::log::info("({}) engine: raster thread merged onto the platform thread",
                   m_index);
  }

  // Per-thread priority setter (opt-in via IVI_DRM_RT=1). See
  // EngineThreadPrioritySetter for the mapping rationale.
  m_custom_task_runners.thread_priority_setter = &EngineThreadPrioritySetter;

  m_args.custom_task_runners = &m_custom_task_runners;

  IHS_TRACE("({}) -Engine::Engine", m_index);
}

Engine::~Engine() {
  // Stop the engine (idempotent) as a fallback for owners that don't drive
  // the explicit shutdown sequence in FlutterView::~FlutterView.
  Shutdown();
  // Free engine_state explicitly here — after Deinitialize/Shutdown have
  // joined all engine threads and drained final callbacks (so user_data
  // dereferences in OnFlutterPlatformMessage hit live state), but before
  // m_platform_task_runner.reset() destroys the task runner that
  // engine_state→messenger holds pointers into.
  m_engine_state.reset();
  m_platform_task_runner.reset();
}

void Engine::Shutdown() {
  if (!m_running) {
    return;  // never started, or already stopped — idempotent
  }
  m_running = false;

#if BUILD_ACCESSIBILITY && BUILD_MCP
  // Before the engine threads go: stop() guarantees no provider callback is in
  // flight when it returns, and releases the hub registration that was keeping
  // semantics on. Safe when start never ran.
  if (m_enable_mcp) {
    // Transport first: it routes into the provider, so stopping the provider
    // while a request was in flight would tear out what that request is
    // standing on. Stop guarantees nothing is in flight when it returns.
    ihs_mcp_transport_stop();
    ihs_mcp_semantics_provider_stop();
  }
#endif
#if BUILD_ACCESSIBILITY
  // After the consumers above are gone, so nothing is mid-read of this tree,
  // and before the engine is torn down, so no publish can arrive for a source
  // that no longer exists. A snapshot a consumer still holds stays valid
  // regardless -- snapshots are refcounted independently of the source.
  if (m_semantics_source != nullptr) {
    ihs_semantics_source_unregister(m_semantics_source);
    m_semantics_source = nullptr;
    if (m_engine_state != nullptr) {
      m_engine_state->semantics_source = nullptr;
    }
  }
  // Additional views go with it, for the same reason and at the same point.
  for (auto& [view_id, view] : m_extra_views) {
    if (view->source != nullptr) {
      ihs_semantics_source_unregister(view->source);
      view->source = nullptr;
    }
  }
  m_extra_views.clear();
#endif
  // Deinitialize stops new frame work; Shutdown joins the platform, UI and
  // rasterizer threads. After this returns nothing in the engine touches the
  // backend (no more VsyncTrampoline / PresentLayers), so the caller may
  // safely release the GL contexts and render surfaces those threads used.
  // On the platform thread, which the engine tied its platform view to
  // (#959).
  if (m_flutter_engine) {
    m_platform_task_runner->RunSync([this]() {
      LibFlutterEngine->Deinitialize(m_flutter_engine);
      LibFlutterEngine->Shutdown(m_flutter_engine);
    });
  }
  // The AOT data is deliberately not collected. FlutterEngineShutdown stops
  // the root isolate, but isolates it spawned live on in the same isolate
  // group, and the Dart VM outlives this engine (it is never shut down, and a
  // second view's engine may still be running on it). Collecting unmaps the
  // snapshot's code while such an isolate can still execute it: one blocked
  // in an FFI call returns into unmapped memory and the process dies with
  // SIGSEGV on its way out. The mapping is released when the process exits.
}

bool Engine::IsRunning() const {
  return m_running;
}

FlutterEngineResult Engine::SendKeyEvent(const FlutterKeyEvent& event,
                                         FlutterKeyEventCallback callback,
                                         void* user_data) const {
  if (!m_running) {
    return kInternalInconsistency;
  }
  return m_platform_task_runner->RunSync([&]() {
    return LibFlutterEngine->SendKeyEvent(m_flutter_engine, &event, callback,
                                          user_data);
  });
}

namespace {

// Engine::Run wraps the backend's compositor so every presented frame's layers
// reach the view's PlatformViewScene, which suspends the platform views that
// left the scene; the backend's callbacks then run with their own user_data.

bool SceneCreateBackingStore(const FlutterBackingStoreConfig* config,
                             FlutterBackingStore* out,
                             void* user_data) {
  const auto& inner = static_cast<Engine*>(user_data)->BackendCompositor();
  return inner.create_backing_store_callback(config, out, inner.user_data);
}

bool SceneCollectBackingStore(const FlutterBackingStore* store,
                              void* user_data) {
  const auto& inner = static_cast<Engine*>(user_data)->BackendCompositor();
  return inner.collect_backing_store_callback(store, inner.user_data);
}

bool ScenePresentLayers(const FlutterLayer** layers,
                        const size_t count,
                        void* user_data) {
  auto* engine = static_cast<Engine*>(user_data);
  engine->GetView()->GetPlatformViewScene().Presented(layers, count);
  const auto& inner = engine->BackendCompositor();
  return inner.present_layers_callback(
      engine->ScalePlatformViewLayers(0, layers, count), count,
      inner.user_data);
}

bool ScenePresentView(const FlutterPresentViewInfo* info) {
  auto* engine = static_cast<Engine*>(info->user_data);
  // Every view: the scene is the union of each view's last frame (#965).
  engine->GetView()->GetPlatformViewScene().Presented(
      info->view_id, info->layers, info->layers_count);
  const auto& inner = engine->BackendCompositor();
  FlutterPresentViewInfo forwarded = *info;
  forwarded.user_data = inner.user_data;
  forwarded.layers = engine->ScalePlatformViewLayers(
      info->view_id, info->layers, info->layers_count);
  return inner.present_view_callback(&forwarded);
}

}  // namespace

const FlutterLayer** Engine::ScalePlatformViewLayers(
    const int64_t view_id,
    const FlutterLayer** layers,
    const size_t count) {
  const double pixel_ratio = ViewPixelRatio(view_id);
  if (m_backend != nullptr) {
    m_backend->SetPresentPixelRatio(pixel_ratio);
  }
  return m_frame_scaler.Scale(layers, count, pixel_ratio);
}

void Engine::RecordViewPixelRatio(const int64_t view_id,
                                  const double pixel_ratio) {
  const std::lock_guard<std::mutex> lock(m_view_pixel_ratio_mu);
  m_view_pixel_ratio[view_id] = pixel_ratio;
}

double Engine::ViewPixelRatio(const int64_t view_id) const {
  const std::lock_guard<std::mutex> lock(m_view_pixel_ratio_mu);
  const auto it = m_view_pixel_ratio.find(view_id);
  return it != m_view_pixel_ratio.end() ? it->second : 0.0;
}

FlutterEngineResult Engine::Run(FlutterDesktopEngineState* state) {
  IHS_TRACE("({}) +Engine::Run", m_index);

  const auto config = m_backend->GetRenderConfig();
  m_compositor = m_backend->GetCompositorConfig();
  m_backend_compositor = m_compositor;
  if (m_view != nullptr && (m_compositor.present_layers_callback != nullptr ||
                            m_compositor.present_view_callback != nullptr)) {
    // Every callback shares user_data, so all of them go through the wrapper.
    m_compositor.user_data = this;
    if (m_backend_compositor.create_backing_store_callback != nullptr) {
      m_compositor.create_backing_store_callback = SceneCreateBackingStore;
    }
    if (m_backend_compositor.collect_backing_store_callback != nullptr) {
      m_compositor.collect_backing_store_callback = SceneCollectBackingStore;
    }
    if (m_backend_compositor.present_layers_callback != nullptr) {
      m_compositor.present_layers_callback = ScenePresentLayers;
    }
    if (m_backend_compositor.present_view_callback != nullptr) {
      m_compositor.present_view_callback = ScenePresentView;
    }
  }
  if (m_compositor.present_layers_callback != nullptr ||
      m_compositor.present_view_callback != nullptr ||
      m_compositor.create_backing_store_callback != nullptr) {
    m_args.compositor = &m_compositor;
  }
  // The engine binds its platform view to the thread it creates it on, the
  // platform runner's, and expects these calls there too (#959).
  FlutterEngineResult result = m_platform_task_runner->RunSync([&]() {
    return LibFlutterEngine->Initialize(FLUTTER_ENGINE_VERSION, &config,
                                        &m_args, state, &m_flutter_engine);
  });
  if (result != kSuccess) {
    ihs::log::error("({}) FlutterEngineRun failed or engine is null", m_index);
    return result;
  }

  result = m_platform_task_runner->RunSync(
      [this]() { return LibFlutterEngine->RunInitialized(m_flutter_engine); });
  if (result == kSuccess) {
    m_running = true;
    IHS_DEBUG("({}) Engine::m_running = {}", m_index, m_running.load());
  }

  // Set available system locales
  SetUpLocales();

  // Set Accessibility Features
  m_platform_task_runner->RunSync([this]() {
    return LibFlutterEngine->UpdateAccessibilityFeatures(
        m_flutter_engine,
        static_cast<FlutterAccessibilityFeature>(m_accessibility_features));
  });

#if BUILD_ACCESSIBILITY
  // Semantics is no longer switched on unconditionally. The hub reference-
  // counts its consumers and asks for it through this host, so a build with
  // the subsystem compiled in but nobody listening costs the engine nothing.
  InstallSemanticsHost();
#if ENABLE_ACCESSKIT
  // Registering is what asks the hub to turn semantics on, so the bridge is
  // created after the host is installed and not before.
  m_accesskit = std::make_unique<accessibility::AccessKitConsumer>();
#endif
#if BUILD_MCP
  // The second half of the double opt-in: the surface is compiled in, and the
  // image asked for it. Starting registers a hub consumer, which is what turns
  // semantics on, so leaving it off really does cost nothing rather than
  // merely hiding the tools.
  if (m_enable_mcp) {
    // Pointers into m_mcp_allowed_tools, which outlives the call. Only built
    // when the image actually set the key: a null list is the compiled
    // default, and an empty non-null one is a read-only surface, so the two
    // must not be conflated here.
    std::vector<const char*> allowed;
    allowed.reserve(m_mcp_allowed_tools.size());
    for (const std::string& name : m_mcp_allowed_tools) {
      allowed.push_back(name.c_str());
    }
    IhsMcpSemanticsConfig policy{};
    policy.struct_size = sizeof(policy);
    policy.narrow_tools = m_mcp_tools_narrowed;
    policy.allowed_tools = allowed.empty() ? nullptr : allowed.data();
    policy.allowed_tool_count = allowed.size();

    const int status = ihs_mcp_semantics_provider_start_with(&policy);
    if (status == IHS_MCP_ERR_INVALID) {
      // A policy that could not be applied leaves nothing running, so the
      // surface is absent rather than open. Loud, because an image that meant
      // to narrow and instead got nothing should not have to find out by
      // noticing an agent cannot connect.
      ihs::log::error(
          "({}) MCP not started: mcp_allowed_tools names a tool that does not "
          "exist",
          m_index);
    }
    if (status == IHS_MCP_OK) {
      ihs::log::info("({}) MCP semantics provider started", m_index);
      // Only once there is something to serve: the transport routes onto the
      // registry, so binding a socket before the provider registered would
      // advertise an empty tool list to whoever connected first.
      IhsMcpTransportConfig transport{};
      transport.struct_size = sizeof(transport);
      const int served = ihs_mcp_transport_start(&transport);
      if (served == IHS_MCP_OK) {
        ihs::log::info("({}) MCP serving on {}", m_index,
                       ihs_mcp_transport_socket_path());
      } else {
        ihs::log::error("({}) MCP transport failed to start: {}", m_index,
                        served);
      }
    } else {
      // Not fatal: the UI is the product and it runs without an agent
      // attached. Loud, though, because the image explicitly asked for this.
      ihs::log::error("({}) MCP semantics provider failed to start: {}",
                      m_index, status);
    }
  }
#endif
#endif

  IHS_TRACE("({}) -Engine::Run", m_index);
  return result;
}

FlutterEngineResult Engine::SetWindowSize(const size_t height,
                                          const size_t width) {
  if (!m_running) {
    return kInternalInconsistency;
  }

  m_prev_height = height;
  m_prev_width = width;
  RecordViewPixelRatio(0, m_prev_pixel_ratio);

  // Set window size
  const FlutterWindowMetricsEvent fwme = {
      .struct_size = sizeof(FlutterWindowMetricsEvent),
      .width = width,
      .height = height,
      .pixel_ratio = m_prev_pixel_ratio,
      .left = 0,
      .top = 0,
      .physical_view_inset_top = 0,
      .physical_view_inset_right = 0,
      .physical_view_inset_bottom = 0,
      .physical_view_inset_left = 0,
      .display_id = homescreen::kPrimaryDisplayId,
      // The implicit view, id 0. m_index identifies the view within App, not
      // within this engine -- sending it as view_id targeted a non-existent
      // view on every engine past the first, so that engine never scheduled a
      // frame. Added views get their own metrics through AddView and
      // SetViewSize.
      .view_id = 0,
      // The engine gained optional size constraints; this port does not
      // negotiate them, so declare their absence explicitly rather than
      // leaving the trailing members to implicit initialization.
      .has_constraints = false,
      .min_width_constraint = 0,
      .min_height_constraint = 0,
      .max_width_constraint = 0,
      .max_height_constraint = 0};

  if (m_platform_task_runner->RunSync([&]() {
        return LibFlutterEngine->SendWindowMetricsEvent(m_flutter_engine,
                                                        &fwme);
      }) != kSuccess) {
    ihs::log::critical("({}) Failed send initial window size to flutter",
                       m_index);
    assert(false);
  }

  return kSuccess;
}

void Engine::OnAddViewComplete(const FlutterAddViewResult* result) {
  if (result == nullptr) {
    return;
  }
  auto* self = static_cast<Engine*>(result->user_data);
  const size_t idx = self != nullptr ? self->m_index : 0;
  if (!result->added) {
    if (self != nullptr) {
      self->m_added_views.fetch_sub(1, std::memory_order_acq_rel);
    }
    ihs::log::error("({}) FlutterEngineAddView failed", idx);
  } else {
    ihs::log::debug("({}) view added", idx);
  }
}

void Engine::OnRemoveViewComplete(const FlutterRemoveViewResult* result) {
  if (result == nullptr) {
    return;
  }
  // The baton RemoveView allocated: the result carries no view id.
  const std::unique_ptr<RemoveViewBaton> baton(
      static_cast<RemoveViewBaton*>(result->user_data));
  Engine* self = baton ? baton->engine : nullptr;
  const size_t idx = self != nullptr ? self->m_index : 0;
  if (self != nullptr) {
    {
      std::scoped_lock lock(self->m_views_removing_mu);
      self->m_views_removing.erase(baton->view_id);
    }
    self->m_views_removing_cv.notify_all();
    // The engine presents the view no more: what only it showed has left
    // the scene (#965).
    if (result->removed && self->GetView() != nullptr) {
      self->GetView()->GetPlatformViewScene().ForgetView(baton->view_id);
    }
    // Nor is its display's clock reported (#966).
    if (result->removed) {
      ivi::ViewFrameClocks::Instance().Forget(baton->view_id);
    }
  }
  if (!result->removed) {
    if (self != nullptr) {
      self->m_added_views.fetch_add(1, std::memory_order_acq_rel);
    }
    ihs::log::error("({}) FlutterEngineRemoveView failed", idx);
  } else {
    ihs::log::debug("({}) view removed", idx);
  }
}

FlutterEngineResult Engine::SetViewSize(const int64_t view_id,
                                        const size_t width,
                                        const size_t height,
                                        const double pixel_ratio,
                                        const uint64_t display_id) {
  if (!m_running) {
    return kInternalInconsistency;
  }
  RecordViewPixelRatio(view_id, pixel_ratio);
  const FlutterWindowMetricsEvent fwme = {
      .struct_size = sizeof(FlutterWindowMetricsEvent),
      .width = width,
      .height = height,
      .pixel_ratio = pixel_ratio,
      .left = 0,
      .top = 0,
      .physical_view_inset_top = 0,
      .physical_view_inset_right = 0,
      .physical_view_inset_bottom = 0,
      .physical_view_inset_left = 0,
      .display_id = display_id,
      .view_id = view_id,
      .has_constraints = false,
      .min_width_constraint = 0,
      .min_height_constraint = 0,
      .max_width_constraint = 0,
      .max_height_constraint = 0};
  return m_platform_task_runner->RunSync([&]() {
    return LibFlutterEngine->SendWindowMetricsEvent(m_flutter_engine, &fwme);
  });
}

FlutterEngineResult Engine::AddView(const int64_t view_id,
                                    const size_t width,
                                    const size_t height,
                                    const double pixel_ratio,
                                    const uint64_t display_id) {
  if (!m_running) {
    return kInternalInconsistency;
  }
  if (LibFlutterEngine->AddView == nullptr) {
    ihs::log::error(
        "({}) engine library has no FlutterEngineAddView; multi-view "
        " is unavailable",
        m_index);
    return kInternalInconsistency;
  }
  {
    // A removal of this id still in the engine would collect the new view's
    // raster state along with the old one's.
    std::unique_lock lock(m_views_removing_mu);
    if (!m_views_removing_cv.wait_for(lock, std::chrono::seconds(1), [&] {
          return m_views_removing.count(view_id) == 0;
        })) {
      ihs::log::error("({}) view {} is still being removed; not adding it",
                      m_index, view_id);
      return kInternalInconsistency;
    }
  }
  RecordViewPixelRatio(view_id, pixel_ratio);
  // view_metrics is copied synchronously inside FlutterEngineAddView (the info
  // may be freed once it returns), so a local is safe. The metric's view_id
  // must match the info's view_id.
  const FlutterWindowMetricsEvent metrics = {
      .struct_size = sizeof(FlutterWindowMetricsEvent),
      .width = width,
      .height = height,
      .pixel_ratio = pixel_ratio,
      .left = 0,
      .top = 0,
      .physical_view_inset_top = 0,
      .physical_view_inset_right = 0,
      .physical_view_inset_bottom = 0,
      .physical_view_inset_left = 0,
      .display_id = display_id,
      .view_id = view_id,
      // The engine gained optional size constraints; this port does not
      // negotiate them, so declare their absence explicitly rather than
      // leaving the trailing members to implicit initialization.
      .has_constraints = false,
      .min_width_constraint = 0,
      .min_height_constraint = 0,
      .max_width_constraint = 0,
      .max_height_constraint = 0};
  const FlutterAddViewInfo info = {
      .struct_size = sizeof(FlutterAddViewInfo),
      .view_id = view_id,
      .view_metrics = &metrics,
      .user_data = this,
      .add_view_callback = &Engine::OnAddViewComplete};
  // Its display's vblanks are reported from now on (#966).
  ivi::ViewFrameClocks::Instance().Track(view_id);
  const FlutterEngineResult result = m_platform_task_runner->RunSync(
      [&]() { return LibFlutterEngine->AddView(m_flutter_engine, &info); });
  if (result != kSuccess) {
    ivi::ViewFrameClocks::Instance().Forget(view_id);
  } else {
    m_added_views.fetch_add(1, std::memory_order_acq_rel);
  }
  return result;
}

void Engine::SendViewFocus(const int64_t view_id, const bool focused) {
  if (!m_running || LibFlutterEngine->SendViewFocusEvent == nullptr ||
      !m_platform_task_runner) {
    return;
  }
  asio::post(
      *m_platform_task_runner->GetStrandContext(), [this, view_id, focused]() {
        if (m_flutter_engine == nullptr) {
          return;
        }
        const FlutterViewFocusEvent event = {
            .struct_size = sizeof(FlutterViewFocusEvent),
            .view_id = view_id,
            .state = focused ? kFocused : kUnfocused,
            .direction = kUndefined,
        };
        if (LibFlutterEngine->SendViewFocusEvent(m_flutter_engine, &event) !=
            kSuccess) {
          ihs::log::warn("({}) view {} focus event refused", m_index, view_id);
        }
      });
}

bool Engine::ScheduleFrame() {
  if (!m_running || m_flutter_engine == nullptr || !m_platform_task_runner) {
    return false;
  }
  m_platform_task_runner->Post([this] {
    if (m_flutter_engine != nullptr) {
      LibFlutterEngine->ScheduleFrame(m_flutter_engine);
    }
  });
  return true;
}

FlutterEngineResult Engine::RemoveView(const int64_t view_id) {
  if (!m_running) {
    return kInternalInconsistency;
  }
  if (LibFlutterEngine->RemoveView == nullptr) {
    return kInternalInconsistency;
  }
  const FlutterRemoveViewInfo info = {
      .struct_size = sizeof(FlutterRemoveViewInfo),
      .view_id = view_id,
      .user_data = new RemoveViewBaton{this, view_id},
      .remove_view_callback = &Engine::OnRemoveViewComplete};
  {
    std::scoped_lock lock(m_views_removing_mu);
    m_views_removing.insert(view_id);
  }
  const auto result = m_platform_task_runner->RunSync(
      [&]() { return LibFlutterEngine->RemoveView(m_flutter_engine, &info); });
  if (result != kSuccess) {
    // Refused before the engine took it: no callback will come.
    delete static_cast<RemoveViewBaton*>(info.user_data);
    {
      std::scoped_lock lock(m_views_removing_mu);
      m_views_removing.erase(view_id);
    }
    m_views_removing_cv.notify_all();
  } else {
    m_added_views.fetch_sub(1, std::memory_order_acq_rel);
    {
      const std::lock_guard<std::mutex> lock(m_view_pixel_ratio_mu);
      m_view_pixel_ratio.erase(view_id);
    }
    std::scoped_lock lock(m_pointer_mutex);
    m_view_pointer_scale.erase(view_id);
  }
  return result;
}

FlutterEngineResult Engine::SetPixelRatio(double pixel_ratio) {
  if (!m_running) {
    return kInternalInconsistency;
  }

  assert(m_prev_width);
  assert(m_prev_height);

  m_prev_pixel_ratio = pixel_ratio;
  RecordViewPixelRatio(0, pixel_ratio);

  // Set window size
  const FlutterWindowMetricsEvent fwme = {
      .struct_size = sizeof(FlutterWindowMetricsEvent),
      .width = m_prev_width,
      .height = m_prev_height,
      .pixel_ratio = pixel_ratio,
      .left = 0,
      .top = 0,
      .physical_view_inset_top = 0,
      .physical_view_inset_right = 0,
      .physical_view_inset_bottom = 0,
      .physical_view_inset_left = 0,
      .display_id = homescreen::kPrimaryDisplayId,
      // The implicit view, id 0. m_index identifies the view within App, not
      // within this engine -- sending it as view_id targeted a non-existent
      // view on every engine past the first, so that engine never scheduled a
      // frame. Added views get their own metrics through AddView and
      // SetViewSize.
      .view_id = 0,
      // The engine gained optional size constraints; this port does not
      // negotiate them, so declare their absence explicitly rather than
      // leaving the trailing members to implicit initialization.
      .has_constraints = false,
      .min_width_constraint = 0,
      .min_height_constraint = 0,
      .max_width_constraint = 0,
      .max_height_constraint = 0};

  const auto result = m_platform_task_runner->RunSync([&]() {
    return LibFlutterEngine->SendWindowMetricsEvent(m_flutter_engine, &fwme);
  });
  if (result != kSuccess) {
    ihs::log::critical("({}) Failed send initial window size to flutter",
                       m_index);
    assert(false);
  }

  IHS_TRACE("({}) SetWindowSize: width={}, height={}, pixel_ratio={}", m_index,
            m_prev_width, m_prev_height, pixel_ratio);
  return kSuccess;
}

ihs::CacheDir Engine::GetCacheDir(const size_t index) {
  // Nothing here is fatal. This used to call the throwing overload of
  // create_directories from the constructor's initializer list, so a read-only
  // rootfs killed the process in std::terminate with nothing logged (#650).
  auto dir = ihs::ResolveCacheDir(Utils::GetConfigHomePath(), {},
                                  "Engine " + std::to_string(index));
  if (ihs::EngineCacheDisabled()) {
    // The cache tamper check (#1024) asked for no persistent cache.
    dir.state = ihs::CacheDirState::kUnusable;
  }
  IHS_DEBUG("({}) PersistentCachePath: {} ({})", index, dir.path.string(),
            dir.state == ihs::CacheDirState::kWritable   ? "writable"
            : dir.state == ihs::CacheDirState::kReadOnly ? "read-only"
                                                         : "unusable");
  return dir;
}

FlutterEngineResult Engine::SendPlatformMessageResponse(
    const FlutterPlatformMessageResponseHandle* handle,
    const uint8_t* data,
    size_t data_length) const {
  if (!m_running) {
    return kInternalInconsistency;
  }

  if (!m_platform_task_runner->IsThreadEqual(pthread_self())) {
    ihs::log::error("Not sending message on Platform Thread");
  }

  return LibFlutterEngine->SendPlatformMessageResponse(m_flutter_engine, handle,
                                                       data, data_length);
}

bool Engine::NotifyLowMemoryWarning() {
  if (m_flutter_engine == nullptr || !m_platform_task_runner) {
    return false;
  }
  // The engine checks it is called on its platform thread.
  m_platform_task_runner->Post([this] {
    if (m_flutter_engine != nullptr && LibFlutterEngine->NotifyLowMemoryWarning(
                                           m_flutter_engine) != kSuccess) {
      ihs::log::warn("[memory] the engine refused the low-memory warning");
    }
  });
  return true;
}

bool Engine::SendPlatformMessage(
    const char* channel,
    std::unique_ptr<std::vector<uint8_t>> message,
    const FlutterPlatformMessageResponseHandle* response_handle) const {
  if (!m_running) {
    return false;
  }

  FlutterEngineResult result;
  if (!m_platform_task_runner->IsThreadEqual(pthread_self())) {
    auto f = m_platform_task_runner->QueuePlatformMessage(channel,
                                                          std::move(message));
    f.wait();
    result = f.get();
  } else {
    const FlutterPlatformMessage msg{sizeof(FlutterPlatformMessage), channel,
                                     message->data(), message->size(),
                                     response_handle};
    result = LibFlutterEngine->SendPlatformMessage(m_flutter_engine, &msg);
  }

  return (result == kSuccess);
}

bool Engine::SendPlatformMessage(const char* channel,
                                 const uint8_t* message,
                                 const size_t message_size) const {
  if (!m_running) {
    return false;
  }

  FlutterEngineResult result;
  if (!m_platform_task_runner->IsThreadEqual(pthread_self())) {
    auto msg =
        std::make_unique<std::vector<uint8_t>>(message, message + message_size);
    auto f =
        m_platform_task_runner->QueuePlatformMessage(channel, std::move(msg));
    f.wait();
    result = f.get();
  } else {
    const FlutterPlatformMessage msg{sizeof(FlutterPlatformMessage), channel,
                                     message, message_size, nullptr};
    result = LibFlutterEngine->SendPlatformMessage(m_flutter_engine, &msg);
  }
  return (result == kSuccess);
}

bool Engine::SendPlatformMessage(const char* channel,
                                 const uint8_t* message,
                                 const size_t message_size,
                                 const FlutterDataCallback reply,
                                 void* userdata) const {
  if (!m_running) {
    return false;
  }
  FlutterPlatformMessageResponseHandle* handle;
  LibFlutterEngine->PlatformMessageCreateResponseHandle(m_flutter_engine, reply,
                                                        userdata, &handle);

  FlutterEngineResult result;
  if (!m_platform_task_runner->IsThreadEqual(pthread_self())) {
    auto msg =
        std::make_unique<std::vector<uint8_t>>(message, message + message_size);
    auto f = m_platform_task_runner->QueuePlatformMessage(
        channel, std::move(msg), handle);
    f.wait();
    result = f.get();
  } else {
    const FlutterPlatformMessage msg{
        sizeof(FlutterPlatformMessage), channel, message, message_size, handle,
    };

    result = LibFlutterEngine->SendPlatformMessage(m_flutter_engine, &msg);
  }
  if (handle != nullptr) {
    LibFlutterEngine->PlatformMessageReleaseResponseHandle(m_flutter_engine,
                                                           handle);
  }

  return result == kSuccess;
}

[[maybe_unused]] FlutterEngineResult Engine::UpdateAccessibilityFeatures(
    int32_t value) {
  m_accessibility_features = value;
  return m_platform_task_runner->RunSync([this, value]() {
    return LibFlutterEngine->UpdateAccessibilityFeatures(
        m_flutter_engine, static_cast<FlutterAccessibilityFeature>(value));
  });
}

// Passes the user's languages to the Flutter engine, so that an app follows
// the system language (LANG and friends) as it does on other Linux
// embedders. Falls back to the compiled-in default when none is set.
void Engine::SetUpLocales() const {
  std::vector<SystemLocale> system_locales = SystemLocales();
  // The script code is only known for the compiled-in default.
  const char* default_script_code = nullptr;
  if (system_locales.empty()) {
    system_locales.push_back(
        {kDefaultLocaleLanguageCode, kDefaultLocaleCountryCode});
    if (kDefaultLocaleScriptCode[0] != '\0') {
      default_script_code = kDefaultLocaleScriptCode;
    }
  }

  // The engine copies the strings, so they only have to outlive the call.
  std::vector<FlutterLocale> locales;
  locales.reserve(system_locales.size());
  for (const auto& l : system_locales) {
    locales.push_back({.struct_size = sizeof(FlutterLocale),
                       .language_code = l.language_code.c_str(),
                       .country_code = l.country_code.empty()
                                           ? nullptr
                                           : l.country_code.c_str(),
                       .script_code = default_script_code,
                       .variant_code = nullptr});
    ihs::log::debug("({}) Locale: {}{}{}", m_index, l.language_code,
                    l.country_code.empty() ? "" : "_", l.country_code);
  }
  std::vector<const FlutterLocale*> flutter_locale_list;
  flutter_locale_list.reserve(locales.size());
  for (const auto& l : locales) {
    flutter_locale_list.push_back(&l);
  }

  FlutterEngineResult result;
  if (!m_platform_task_runner->IsThreadEqual(pthread_self())) {
    auto f = m_platform_task_runner->QueueUpdateLocales(
        std::move(flutter_locale_list));
    f.wait();
    result = f.get();
  } else {
    result = LibFlutterEngine->UpdateLocales(m_flutter_engine,
                                             flutter_locale_list.data(),
                                             flutter_locale_list.size());
  }

  if (result != kSuccess) {
    ihs::log::error("({}) Failed to set up Flutter locales.", m_index);
  }
}

void Engine::CoalesceMouseEvent(const FlutterPointerSignalKind signal,
                                const FlutterPointerPhase phase,
                                const double x,
                                const double y,
                                const double scroll_delta_x,
                                const double scroll_delta_y,
                                const int64_t buttons,
                                const uint64_t timestamp_us,
                                const int64_t view_id,
                                const int32_t device) {
  // 0 = no high-resolution source; stamp with the arrival time (the engine
  // clock is CLOCK_MONOTONIC, so a caller-supplied kernel input timestamp in
  // the same domain slots in directly and predates this by the input path's
  // latency — better data for the framework's velocity tracker/resampler).
  const auto timestamp = timestamp_us != 0
                             ? timestamp_us
                             : LibFlutterEngine->GetCurrentTime() / 1000;

  // Latency probe: a tap fires down then up; stamp both so the last one before
  // a platform-view create burst is the trigger (see pv_latency.h).
  if (phase == kDown || phase == kUp) {
    ivi::pv_latency::MarkInput();
  }

  std::scoped_lock lock(m_pointer_mutex);

  FlutterPointerEvent e{};
  e.struct_size = sizeof(FlutterPointerEvent);
  e.phase = phase;
#if ENV64BIT
  e.timestamp = timestamp;
#elif ENV32BIT
  e.timestamp = static_cast<size_t>(timestamp & 0xFFFFFFFFULL);
#endif
  const double pointer_scale = PointerScaleLocked(view_id);
  e.x = x * pointer_scale;
  e.y = y * pointer_scale;
  e.device = device;
  e.signal_kind = signal;
  e.scroll_delta_x = scroll_delta_x * pointer_scale;
  e.scroll_delta_y = scroll_delta_y * pointer_scale;
  e.device_kind = kFlutterPointerDeviceKindMouse;
  e.buttons = buttons;
  // Which view receives it. Zero is the implicit view, which is what every
  // caller but a synthesized tap on an additional view means -- and what this
  // was before the member was set at all.
  e.view_id = view_id;
  e.pan_x = 0;
  e.pan_y = 0;
  e.scale = 0;
  e.rotation = 0;

  m_pointer_events.emplace_back(e);

  // Wake the main loop so it flushes this batch promptly instead of waiting
  // for its next periodic tick (the loop blocks idle on a static screen).
  MainLoopWaker::instance().Wake();
}

void Engine::CoalesceTouchEvent(const FlutterPointerPhase phase,
                                const double x,
                                const double y,
                                const int32_t device) {
  const TouchEvent e{phase, x, y, device};
  CoalesceTouchFrame(&e, 1);
}

void Engine::SetPointerScale(const double scale, const int64_t view_id) {
  std::scoped_lock lock(m_pointer_mutex);
  if (view_id == 0) {
    m_pointer_scale = scale;
  } else {
    m_view_pointer_scale[view_id] = scale;
  }
}

double Engine::PointerScaleLocked(const int64_t view_id) const {
  if (view_id != 0) {
    if (const auto it = m_view_pointer_scale.find(view_id);
        it != m_view_pointer_scale.end()) {
      return it->second;
    }
  }
  return m_pointer_scale;
}

void Engine::CoalesceTouchFrame(const TouchEvent* events,
                                const size_t count,
                                const uint64_t timestamp_us,
                                const int64_t view_id) {
  if (events == nullptr || count == 0) {
    return;
  }

  // One timestamp for the whole frame: the contacts in a touch frame are
  // logically simultaneous (wl_touch.frame / libinput TOUCH_FRAME group one
  // hardware scan), and a shared timestamp keeps the engine's pointer
  // resampler from interpolating skew between fingers that moved together.
  // 0 = no high-resolution source; stamp with the arrival time.
  const auto timestamp = timestamp_us != 0
                             ? timestamp_us
                             : LibFlutterEngine->GetCurrentTime() / 1000;

  std::scoped_lock lock(m_pointer_mutex);
  const double pointer_scale = PointerScaleLocked(view_id);
  for (size_t i = 0; i < count; ++i) {
    FlutterPointerEvent e{};
    e.struct_size = sizeof(FlutterPointerEvent);
    e.phase = events[i].phase;
#if ENV64BIT
    e.timestamp = timestamp;
#elif ENV32BIT
    e.timestamp = static_cast<size_t>(timestamp & 0xFFFFFFFFULL);
#endif
    e.x = events[i].x * pointer_scale;
    e.y = events[i].y * pointer_scale;
    e.device = events[i].device;
    e.view_id = view_id;
    e.signal_kind = kFlutterPointerSignalKindNone;
    e.scroll_delta_x = 0.0;
    e.scroll_delta_y = 0.0;
    e.device_kind = kFlutterPointerDeviceKindTouch;
    e.buttons = 0;
    e.pan_x = 0;
    e.pan_y = 0;
    e.scale = 0;
    e.rotation = 0;

    m_pointer_events.emplace_back(e);
  }

  // Wake the main loop once per frame so it flushes this batch promptly
  // instead of waiting for its next periodic tick (the loop blocks idle on a
  // static screen). Per-event wakes on a 10-finger controller would be ten
  // eventfd writes per hardware scan for one flush.
  MainLoopWaker::instance().Wake();
}

void Engine::SendPointerEvents() {
  if (m_flutter_engine) {
    std::scoped_lock lock(m_pointer_mutex);
    // Emptiness is checked under the lock, not before it. The main loop
    // flushes this queue as well as the caller, so with the test outside both
    // could pass it and the loser would hand the engine a zero-length batch,
    // which it rejects as invalid arguments.
    if (m_pointer_events.empty()) {
      return;
    }
    // Posted, not waited for: the main loop flushes here, and the batch keeps
    // its order behind what was posted before it (#959).
    m_platform_task_runner->Post([this, batch = std::move(m_pointer_events)]() {
      if (m_running) {
        LibFlutterEngine->SendPointerEvent(m_flutter_engine, batch.data(),
                                           batch.size());
      }
    });
    m_pointer_events.clear();
    m_pointer_events.reserve(kMaxPointerEvent);
  }
}

FlutterEngineAOTData Engine::LoadAotData(const std::string& bundle_path) const {
  std::filesystem::path aot_data_path(bundle_path);
  aot_data_path /= kBundleAot;
  if (!exists(aot_data_path)) {
    IHS_DEBUG("({}) AOT file not present", m_index);
    return nullptr;
  }

  ihs::log::info("({}) Loading AOT: {}", m_index, aot_data_path.c_str());

  FlutterEngineAOTDataSource source = {};
  source.type = kFlutterEngineAOTDataSourceTypeElfPath;
  source.elf_path = aot_data_path.c_str();

  FlutterEngineAOTData data;
  if (kSuccess != LibFlutterEngine->CreateAOTData(&source, &data)) {
    ihs::log::critical("({}) Failed to load AOT data from: {}", m_index,
                       aot_data_path.c_str());
    return nullptr;
  }
  return data;
}

void Engine::OnFlutterPlatformMessage(
    const FlutterPlatformMessage* engine_message,
    void* user_data) {
  if (engine_message->struct_size != sizeof(FlutterPlatformMessage)) {
    ihs::log::error(
        "Invalid message size received. Expected: {} but received {}",
        sizeof(FlutterPlatformMessage), engine_message->struct_size);
    return;
  }

  FlutterDesktopEngineState const* engine_state =
      static_cast<FlutterDesktopEngineState*>(user_data);

  auto* view = engine_state->view_controller == nullptr
                   ? nullptr
                   : engine_state->view_controller->view;

#if DEBUG_PLATFORM_MESSAGES
  std::stringstream ss;
  ss << Hexdump(engine_message->message, engine_message->message_size);
  ihs::log::debug("Channel: \"{}\"\n{}", engine_message->channel, ss.str());
#endif

  engine_state->message_dispatcher->HandleMessage(
      {.struct_size = sizeof(FlutterDesktopMessage),
       .channel = engine_message->channel,
       .message = engine_message->message,
       .message_size = engine_message->message_size,
       .response_handle = engine_message->response_handle},
      [view] {
        if (view) {
          IHS_TRACE("input_block_cb");
        }
      },
      [view] {
        if (view) {
          IHS_TRACE("input_unblock_cb");
        }
      });
}

void Engine::onLogMessageCallback(const char* tag,
                                  const char* message,
                                  void* /* user_data */) {
  // One record per line. Dart print() and debugPrint() arrive here whole, and
  // a stack trace is several lines in one string; without this they run
  // together into a single record. Over-length lines need no handling here --
  // the logging library splits and the drain rejoins them.
  const std::string_view tag_text = tag != nullptr ? tag : "";
  ihs::log::emit_chunked(message, [tag_text](std::string_view line) {
    ihs::log::info("{}: {}", tag_text, line);
  });

#if ENABLE_DLT
  // Route the Flutter engine's message to the DLT bridge under a dedicated
  // context, via the ihs_shared C ABI. The context is acquired on first call
  // and cached for the process lifetime by the bridge.
  static IhsLogContext kEngineCtx("FLTR", "Flutter engine");
  if (kEngineCtx.is_valid()) {
    char buf[256];
    const int n = std::snprintf(buf, sizeof(buf), "%s: %s", tag ? tag : "",
                                message ? message : "");
    if (n > 0) {
      const auto len =
          static_cast<std::size_t>(n < static_cast<int>(sizeof(buf))
                                       ? n
                                       : static_cast<int>(sizeof(buf)) - 1);
      ihs_log(kEngineCtx.index(), IHS_LEVEL_INFO, buf, len);
    }
  }
#endif
}

#if BUILD_ACCESSIBILITY
void Engine::InstallSemanticsHost() {
  IhsSemanticsHost host{};
  host.struct_size = sizeof(IhsSemanticsHost);
  host.user_data = this;

  host.set_semantics_enabled = [](void* user_data, const bool enabled) {
    auto* engine = static_cast<Engine*>(user_data);
    if (engine->m_flutter_engine == nullptr) {
      return;
    }
    // Posted: the hub calls this with its own lock held, and the platform
    // thread takes that lock to publish a tree (#959).
    engine->m_platform_task_runner->Post([engine, enabled]() {
      if (engine->m_running) {
        LibFlutterEngine->UpdateSemanticsEnabled(engine->m_flutter_engine,
                                                 enabled);
      }
    });
  };

  host.dispatch = [](void* user_data, const int64_t view_id,
                     const int32_t node_id, const uint64_t action,
                     const uint8_t* data, const size_t data_length) -> int {
    auto* engine = static_cast<Engine*>(user_data);
    return engine->DispatchSemanticsAction(view_id, node_id, action, data,
                                           data_length);
  };

  // The source is the view, so its own id is used rather than the one the hub
  // passes through -- the same rule dispatch follows. This source is the
  // engine's implicit view.
  host.send_pointer_tap = [](void* user_data, const int64_t /* view_id */,
                             const double x, const double y) -> int {
    auto* engine = static_cast<Engine*>(user_data);
    return engine->SendSyntheticTap(0, x, y);
  };

  // App assigned this name and keeps it unique among live views, so there is
  // nothing to fall back to here. It was derived before the engine started
  // because the application is told it too -- one name, decided once, for the
  // tree an agent reads and the tools it calls.
  IhsSemanticsSourceDesc desc{};
  desc.struct_size = sizeof(desc);
  desc.name = m_view_name.c_str();
  desc.host = host;
  if (ihs_semantics_source_register(&desc, &m_semantics_source) !=
      IHS_SEMANTICS_OK) {
    ihs::log::error(
        "({}) semantics source '{}' was refused; this view publishes no tree",
        m_index, m_view_name);
    m_semantics_source = nullptr;
  }

  // The publish callback reaches the source through the engine state, which is
  // what it already has: the tree and the source it belongs to travel
  // together, because publishing one without the other is the defect.
  if (m_engine_state != nullptr) {
    m_engine_state->semantics_source = m_semantics_source;
    m_engine_state->engine = this;
  }
}

int Engine::SendSyntheticTap(const int64_t view_id,
                             const double x,
                             const double y) {
  if (m_flutter_engine == nullptr) {
    return IHS_SEMANTICS_ERR_UNAVAILABLE;
  }

  // Posted rather than sent here: the coalescing buffer is drained on the
  // platform thread, and a caller may be on any thread.
  asio::post(
      *m_platform_task_runner->GetStrandContext(), [this, view_id, x, y]() {
        if (m_flutter_engine == nullptr) {
          return;
        }
        // Add, then down, then up -- the sequence a real seat produces. Sent
        // through the ordinary coalescing path rather than around it, so a
        // synthesized tap is hit-tested, scaled and batched exactly as a
        // physical one is; anything else would make the fallback behave unlike
        // the input it stands in for.
        CoalesceMouseEvent(kFlutterPointerSignalKindNone, kAdd, x, y, 0.0, 0.0,
                           0, 0, view_id);
        CoalesceMouseEvent(kFlutterPointerSignalKindNone, kDown, x, y, 0.0, 0.0,
                           kFlutterPointerButtonMousePrimary, 0, view_id);
        SendPointerEvents();
        // Release in a later task, not the same batch. A down and an up
        // delivered in one packet are one frame's worth of input with no
        // interval between them, which is not a gesture any recognizer is
        // looking for.
        asio::post(*m_platform_task_runner->GetStrandContext(), [this, view_id,
                                                                 x, y]() {
          if (m_flutter_engine == nullptr) {
            return;
          }
          CoalesceMouseEvent(kFlutterPointerSignalKindNone, kUp, x, y, 0.0, 0.0,
                             kFlutterPointerButtonMousePrimary, 0, view_id);
          SendPointerEvents();
        });
      });

  // Accepted for delivery. Whether anything was under the point is not
  // knowable here, and reporting success as though it were would be the
  // silent-guess behavior this path is deliberately not: a coordinate tap is
  // asked for explicitly, never substituted for a failed lookup.
  return IHS_SEMANTICS_OK;
}

int Engine::DispatchSemanticsAction(const int64_t view_id,
                                    const int32_t node_id,
                                    const uint64_t action,
                                    const uint8_t* data,
                                    const size_t data_length) {
  if (m_flutter_engine == nullptr) {
    return IHS_SEMANTICS_ERR_UNAVAILABLE;
  }

  const FlutterSemanticsAction fl_action =
      accessibility::ToFlutterSemanticsAction(action);
  if (fl_action == static_cast<FlutterSemanticsAction>(0)) {
    // The hub's action bits are its own; one with no framework equivalent is
    // a translation gap, not something to forward as a zero mask.
    return IHS_SEMANTICS_ERR_UNSUPPORTED_ACTION;
  }

  // Encode here rather than in the hub: `data` arrives in the hub's own plain
  // layout, and this is the only side that links Flutter, so consumers need no
  // codec and the hub ABI keeps Flutter's wire format out of it.
  auto encoded =
      accessibility::EncodeActionArguments(action, data, data_length);
  if (!encoded.has_value()) {
    // The argument did not match what the action takes. Refusing beats
    // forwarding: a malformed payload is dropped framework-side in silence,
    // so the caller would see a successful dispatch that did nothing.
    return IHS_SEMANTICS_ERR_INVALID;
  }

  // The hub does not thread-hop -- deliberately, since the task runner is
  // ours. The encoded buffer moves with the post: `data` is only valid for
  // this call, and the engine reads the bytes on the platform thread after.
  std::vector<uint8_t> payload = std::move(encoded.value());

  // The strand is serviced by the same thread that runs Flutter tasks, so
  // posting here lands the call on the platform thread with no extra
  // synchronization.
  asio::post(
      *m_platform_task_runner->GetStrandContext(),
      [this, view_id, node_id, fl_action,
       payload = std::move(payload)]() mutable {
        if (m_flutter_engine == nullptr) {
          return;
        }
        const uint8_t* bytes = payload.empty() ? nullptr : payload.data();
        switch (accessibility::ChooseSemanticsDispatch(
            LibFlutterEngine->SendSemanticsAction != nullptr, view_id)) {
          case accessibility::SemanticsDispatchRoute::kSendWithViewId: {
            FlutterSendSemanticsActionInfo info = {};
            info.struct_size = sizeof(FlutterSendSemanticsActionInfo);
            info.view_id = view_id;
            info.node_id = static_cast<uint64_t>(node_id);
            info.action = fl_action;
            info.data = bytes;
            info.data_length = payload.size();
            LibFlutterEngine->SendSemanticsAction(m_flutter_engine, &info);
            return;
          }
          case accessibility::SemanticsDispatchRoute::kDeprecatedImplicitView:
            LibFlutterEngine->DispatchSemanticsAction(
                m_flutter_engine, static_cast<uint64_t>(node_id), fl_action,
                bytes, payload.size());
            return;
          case accessibility::SemanticsDispatchRoute::kRefuseMultiview:
            // The deprecated entry point has no view id, so this action
            // would land on the implicit view -- a different control
            // than the caller named, activated silently.
            ihs::log::warn(
                "Dropping semantics action for view {}: this engine "
                "only exposes the single-view dispatch entry point",
                view_id);
            return;
        }
      });

  // Accepted for delivery. Whether the widget does anything with it is not
  // knowable here, and the hub's contract says so.
  return IHS_SEMANTICS_OK;
}

void Engine::onSemanticsUpdateCallback(const FlutterSemanticsUpdate2* update,
                                       void* user_data) {
  FlutterDesktopEngineState const* engine_state =
      static_cast<FlutterDesktopEngineState*>(user_data);

  IHS_TRACE(
      "[onSemanticsUpdateCallback] struct_size: {}, node_count: {} "
      "custom_action_count: {}",
      update->struct_size, update->node_count, update->custom_action_count);

  if (engine_state->engine == nullptr) {
    return;
  }
  engine_state->engine->PublishSemanticsUpdate(update);
}

void Engine::PublishSemanticsUpdate(const FlutterSemanticsUpdate2* update) {
  // Which view this batch describes. Appended to the struct after its initial
  // layout, so an engine older than the member reports a smaller size and every
  // batch is the implicit view -- which is what such an engine can produce.
  constexpr size_t kViewIdNeeded =
      offsetof(FlutterSemanticsUpdate2, view_id) + sizeof(update->view_id);
  const int64_t view_id =
      update->struct_size >= kViewIdNeeded ? update->view_id : 0;

  // The implicit view keeps the tree and source already in place. Every
  // Wayland configuration is one view per engine and never reaches the branch
  // below.
  if (view_id == 0) {
    auto* tree = m_engine_state->accessibility_tree;
    if (tree == nullptr) {
      return;
    }
    tree->HandleFlutterUpdate(update);
    // Whole-tree publication, at the batch boundary, because that is the only
    // point at which the mirror is known consistent.
    const int status =
        accessibility::PublishTree(*tree, m_engine_state->semantics_source);
    if (status != IHS_SEMANTICS_OK) {
      ihs::log::warn("({}) failed to publish semantics snapshot: {}", m_index,
                     status);
    }
    return;
  }

  auto& slot = m_extra_views[view_id];
  if (slot == nullptr) {
    slot = std::make_unique<ViewSemantics>();
    slot->engine = this;
    slot->view_id = view_id;

    IhsSemanticsHost host{};
    host.struct_size = sizeof(host);
    host.user_data = slot.get();
    // Semantics is an engine-wide switch, so every view on this engine asks
    // the same question of it. Repeating it is harmless and simpler than
    // tracking which view spoke first.
    host.set_semantics_enabled = [](void* user_data, const bool enabled) {
      auto* view = static_cast<ViewSemantics*>(user_data);
      if (view->engine->m_flutter_engine == nullptr) {
        return;
      }
      // Posted, for the same reason as the implicit view's.
      Engine* engine = view->engine;
      engine->m_platform_task_runner->Post([engine, enabled]() {
        if (engine->m_running) {
          LibFlutterEngine->UpdateSemanticsEnabled(engine->m_flutter_engine,
                                                   enabled);
        }
      });
    };
    // The view is the source, so its own id is used rather than the one the
    // hub passes through. That is what makes an action come back to the view
    // whose tree it was read from.
    host.dispatch = [](void* user_data, int64_t /* view_id */,
                       const int32_t node_id, const uint64_t action,
                       const uint8_t* data, const size_t data_length) -> int {
      auto* view = static_cast<ViewSemantics*>(user_data);
      return view->engine->DispatchSemanticsAction(view->view_id, node_id,
                                                   action, data, data_length);
    };
    host.send_pointer_tap = [](void* user_data, const int64_t /* view_id */,
                               const double x, const double y) -> int {
      auto* view = static_cast<ViewSemantics*>(user_data);
      return view->engine->SendSyntheticTap(view->view_id, x, y);
    };

    // Named from the view it belongs to, so a reader can see which output it
    // is looking at and which engine it came from.
    const std::string name = m_view_name + "." + std::to_string(view_id);
    IhsSemanticsSourceDesc desc{};
    desc.struct_size = sizeof(desc);
    desc.name = name.c_str();
    desc.host = host;
    if (ihs_semantics_source_register(&desc, &slot->source) !=
        IHS_SEMANTICS_OK) {
      ihs::log::error(
          "({}) semantics source '{}' was refused; that view "
          "publishes no tree",
          m_index, name);
      slot->source = nullptr;
    } else {
      ihs::log::info("({}) view {} publishes as '{}'", m_index, view_id, name);
    }
  }

  slot->tree.HandleFlutterUpdate(update);
  const int status = accessibility::PublishTree(slot->tree, slot->source);
  if (status != IHS_SEMANTICS_OK) {
    ihs::log::warn("({}) failed to publish semantics for view {}: {}", m_index,
                   view_id, status);
  }
}
#endif
#if BUILD_WATCHDOG
void Engine::PetWatchdogViaCallback() {
  if (!m_flutter_engine) {
    return;
  }

  LibFlutterEngine->PostCallbackOnAllNativeThreads(
      m_flutter_engine,
      [](FlutterNativeThreadType type, void* /*user_data*/) {
        if (type == kFlutterNativeThreadTypeRender) {
#if BUILD_WATCHDOG
          Watchdog::getInstance().pet(WATCHDOG_SOURCE_RENDER_THREAD);
#endif
        }
      },
      nullptr);
}
#endif