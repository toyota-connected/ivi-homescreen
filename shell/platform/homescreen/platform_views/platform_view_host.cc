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

#include "platform_view_host.h"

#include "config/common.h"  // BUILD_COMPOSITOR
#include "engine.h"
#include "flutter_desktop_engine_state.h"
#include "flutter_desktop_texture_registrar.h"
#include "logging/logging.h"
#include "profiling/frame_profile.h"  // the IVI_PROFILE gate

#include <pthread.h>

#include "asio/post.hpp"

#include "ihs/platform_view.h"
#include "ihs/platform_view_host.h"

#include "backend/backend.h"
#include "flutter_desktop_view_controller_state.h"
#include "view/flutter_view.h"
#include "vsync/frame_clock.h"
#include "vsync/ivsync_provider.h"

// The backend's device and assets need no compositor: a plugin that renders a
// Flutter texture asks for the Vulkan or EGL context whichever way the shell
// was built.  These hooks are installed in both configurations below.
namespace {

// Reaches the active Backend for the engine the host was installed for.
Backend* BackendOf(void* user_data) {
  auto* state = static_cast<FlutterDesktopEngineState*>(user_data);
  if (state != nullptr && state->view_controller != nullptr &&
      state->view_controller->view != nullptr) {
    return state->view_controller->view->GetBackend();
  }
  return nullptr;
}

int HostVulkanContext(void* user_data, IhsVulkanContext* out) {
  Backend* backend = BackendOf(user_data);
  BackendVulkanContext vk{};
  if (backend == nullptr || !backend->GetVulkanContext(&vk)) {
    return IHS_PV_ERR_UNSUPPORTED;
  }
  out->instance = vk.instance;
  out->physical_device = vk.physical_device;
  out->device = vk.device;
  out->queue = vk.queue;
  out->queue_family_index = vk.queue_family_index;
  out->get_instance_proc_addr = vk.get_instance_proc_addr;
  // Device extensions let the plugin gate optional paths (e.g. sync_file
  // acquire) on the shared device's capabilities. Storage is backend-owned and
  // outlives this context.
  out->device_extensions = vk.device_extensions;
  out->device_extension_count = vk.device_extension_count;
  out->api_version = vk.api_version;
  out->instance_extensions = vk.instance_extensions;
  out->instance_extension_count = vk.instance_extension_count;
  // No queue lock or VMA allocator yet: both stay null.
  return IHS_PV_OK;
}

int HostEglContext(void* user_data, IhsEglContext* out) {
  Backend* backend = BackendOf(user_data);
  BackendEglContext egl{};
  if (backend == nullptr || !backend->GetEglContext(&egl)) {
    return IHS_PV_ERR_UNSUPPORTED;
  }
  out->egl_display = egl.display;
  out->egl_context = egl.share_context;
  out->egl_config = egl.config;
  out->gbm_device = egl.gbm_device;
  return IHS_PV_OK;
}

// The registrar a compiled-in plugin reaches through its plugin registrar,
// for a library that has none. Null while there is nothing to register with:
// no running engine, teardown under way (the same gate the texture entry
// points apply), or a backend whose engine cannot sample a texture.
FlutterDesktopTextureRegistrar* HostTextureRegistrar(void* user_data) {
  const auto* state = static_cast<FlutterDesktopEngineState*>(user_data);
  if (state == nullptr || state->flutter_engine == nullptr ||
      state->texture_registrar == nullptr ||
      state->texture_registrar->shutting_down.load(std::memory_order_acquire)) {
    return nullptr;
  }
  const Backend* backend = BackendOf(user_data);
  if (backend == nullptr || !backend->SamplesExternalTextures()) {
    return nullptr;
  }
  return state->texture_registrar.get();
}

// ihs_pv_flutter_frame_clock. Any thread, so it reads the process-wide clock
// and never |user_data|'s engine.
int HostFlutterFrameClock(void* /* user_data */, IhsFlutterFrameClock* out) {
  ivi::FrameClock::Reading reading;
  switch (ivi::FrameClock::Instance().Read(&reading)) {
    case ivi::FrameClock::State::kNoEngine:
      return IHS_PV_ERR_NO_BACKEND;
    case ivi::FrameClock::State::kNoSource:
      return IHS_PV_ERR_UNSUPPORTED;
    case ivi::FrameClock::State::kLive:
      break;
  }
  if (reading.vblank_ns == 0 || reading.period_ns == 0) {
    return IHS_PV_ERR_UNSUPPORTED;  // no vblank delivered yet
  }
  out->vblank_ns = reading.vblank_ns;
  out->period_ns = reading.period_ns;
  out->hand_out_ns = reading.hand_out_ns;
  out->flags = reading.paced ? IHS_FLUTTER_FRAME_PACED : 0u;
  return IHS_PV_OK;
}

// ihs_pv_flutter_view_frame_clock. Any thread, like HostFlutterFrameClock:
// view 0 is the engine's clock, and every other view its display's, from the
// process-wide table its backend publishes into.
int HostFlutterViewFrameClock(void* user_data,
                              const int64_t view_id,
                              IhsFlutterFrameClock* out) {
  if (view_id == 0) {
    const int rc = HostFlutterFrameClock(user_data, out);
    if (rc == IHS_PV_OK) {
      out->flags |= IHS_FLUTTER_FRAME_DRIVES_ENGINE;
    }
    return rc;
  }
  if (ivi::FrameClock::Instance().Read(nullptr) ==
      ivi::FrameClock::State::kNoEngine) {
    return IHS_PV_ERR_NO_BACKEND;
  }
  ivi::ViewFrameClocks::Reading reading;
  if (!ivi::ViewFrameClocks::Instance().Read(view_id, &reading)) {
    return IHS_PV_ERR_UNSUPPORTED;  // not live, or no vblank reported yet
  }
  out->vblank_ns = reading.vblank_ns;
  out->period_ns = reading.period_ns;
  out->hand_out_ns = 0;
  out->flags = 0;
  return IHS_PV_OK;
}

// The engine runs from here on: its vsync provider, if it has one, publishes
// when its frames begin. Platform thread, at install.
void StartFrameClock(void* user_data) {
  ivi::FrameClock::Instance().SetState(ivi::FrameClock::State::kNoSource);
  if (Backend* backend = BackendOf(user_data)) {
    if (ivi::IVsyncProvider* source = backend->FrameClockSource()) {
      source->PublishFrameClock(true);
    }
  }
}

// Process-global host; user_data re-points at the most recently installed
// engine (single-engine today).
const char* HostAssetsPath(void* user_data) {
  const auto* state = static_cast<FlutterDesktopEngineState*>(user_data);
  if (state == nullptr || state->flutter_asset_directory.empty()) {
    return nullptr;
  }
  // Borrowed: owned by the engine state, which outlives every platform view.
  return state->flutter_asset_directory.c_str();
}

// The platform task runner. The engine state is handed it only once the engine
// is running, but the runner exists, and runs tasks, from the Engine's
// construction -- and a plugin's Dart side runs on the UI thread from the
// moment the engine starts, so it can ask in between. Ask the engine then.
TaskRunner* PlatformRunnerOf(const FlutterDesktopEngineState* state) {
  if (state == nullptr) {
    return nullptr;
  }
  if (state->platform_task_runner != nullptr) {
    return state->platform_task_runner;
  }
  if (state->view_controller != nullptr &&
      state->view_controller->engine != nullptr) {
    return state->view_controller->engine->GetPlatformTaskRunner();
  }
  return nullptr;
}

// Any thread.  Built with or without the compositor: a plugin that keeps the
// platform thread free while it waits for something needs the way back.
int HostPostPlatformTask(void* user_data,
                         IhsPvTaskFn fn,
                         void* task_user_data) {
  auto* state = static_cast<FlutterDesktopEngineState*>(user_data);
  if (state == nullptr) {
    return IHS_PV_ERR_NO_BACKEND;
  }
  TaskRunner* runner = PlatformRunnerOf(state);
  if (runner == nullptr || runner->GetStrandContext() == nullptr) {
    return IHS_PV_ERR_NO_BACKEND;  // before start-up or after teardown
  }
  asio::post(*runner->GetStrandContext(),
             [fn, task_user_data]() { fn(task_user_data); });
  return IHS_PV_OK;
}

int HostIsPlatformThread(void* user_data) {
  const TaskRunner* runner =
      PlatformRunnerOf(static_cast<FlutterDesktopEngineState*>(user_data));
  if (runner == nullptr) {
    return 0;
  }
  return runner->IsThreadEqual(pthread_self()) ? 1 : 0;
}

}  // namespace

// The host bridges an ihs_pv plugin into the shell's compositor, so it only has
// work to do when the compositor is built. Without it, installing the host
// would register views the compositor can never place — make it a no-op
// instead.
#if BUILD_COMPOSITOR

#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iterator>  // std::size over the advertised format table
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#if IVI_HAVE_VULKAN
#include <vulkan/vulkan.h>
#endif

#include "asio/post.hpp"

#include "backend/backend.h"
#include "backend/drm_render_node.h"
#include "deferred_retire_set.h"
#include "fence_relay.h"
#include "shm_slots.h"
#if IVI_HAVE_VULKAN
#include "dmabuf_vulkan_import.h"
#endif
#if IVI_HAVE_EGL
#include <EGL/egl.h>
#include <EGL/eglext.h>

#include "egl_dmabuf_import.h"
#endif
#include "flutter_desktop_view_controller_state.h"
#include "platform_view.h"
#include "platform_view_listener.h"
#include "platform_view_registry.h"
#include "task_runner.h"
#include "view/compositor_surface_interface.h"
#include "view/flutter_view.h"

namespace {

// Whether a frame of @p modifier on the @p count plane @p fds is Broadcom SAND
// with its planes in separate dma-bufs, which a KMS plane cannot show
// correctly. The SAND modifier carries one column height for every plane, and
// the DRM core takes one modifier per framebuffer. A decoder that writes chroma
// as a tiled image of its own (rpi-hevc-dec) gives it half the luma's column
// height, so the HVS strides the chroma columns wrongly and the picture goes
// green. drm_fourcc.h says as much: UV in a separate tiled image is not
// supported under this modifier. Composited, the frame is sampled correctly.
bool SeparateSandPlanes(const uint64_t modifier,
                        const int* const fds,
                        const uint32_t count) {
  // fourcc_mod_broadcom_mod: the vendor code without the column-height
  // parameter in bits 8..55.
  constexpr uint64_t kParamBits = 0xffffffffffffULL << 8;
  constexpr uint64_t kSand32 = 0x0700000000000002ULL;
  constexpr uint64_t kSand256 = 0x0700000000000005ULL;
  const uint64_t base = modifier & ~kParamBits;
  if (base < kSand32 || base > kSand256 || count < 2) {
    return false;
  }
  // Two fds of one dma-buf share its inode.
  struct stat first{};
  if (::fstat(fds[0], &first) != 0) {
    return true;  // cannot tell: composite, which is always correct
  }
  for (uint32_t i = 1; i < count; ++i) {
    struct stat st{};
    if (::fstat(fds[i], &st) != 0 || st.st_dev != first.st_dev ||
        st.st_ino != first.st_ino) {
      return true;
    }
  }
  return false;
}

// Submits seen and nudges actually posted, windowed.
//
// A producer's rate and the shell's present rate are different numbers, and on
// a backend that composites a platform view inside PresentLayers nothing
// counted the submits in between: the present census counts frames that
// reached scanout and a producer's own trace counts frames it rendered, so a
// rate that will not rise could be either side and neither number said which.
// Measured on an SA8155P, a producer called 17 times a second rendered 4.4,
// submitted 4.3 and the panel showed 4.0 -- a nudge for every submit, which is
// what ruled the shell out and sent the search into the producer, where a
// 200 ms GPU frame was waiting. Counted at the submit entry points rather than
// at the nudge, because a submit the host rejects never reaches the nudge and
// that difference is the thing being measured.
//
// nudges trails submits by one in a healthy run: the count is incremented
// inside the task posted to the platform thread, so the newest submit's nudge
// has usually not run when the line is written. A real loss shows up as
// dropped, which names the early return that took it.
//
// The first three are at info, on DrmBackend::LogPresentedFrame's terms: they
// confirm the seam is live and then stop. The windowed line is behind
// IVI_PROFILE, because a heartbeat is a heartbeat -- at 60 Hz this window is
// half a second, which in the field is tens of thousands of lines a day in a
// log an operator is meant to read. FrameProfile::Enabled is the gate the rest
// of the shell's measurement uses, so IVI_PROFILE=1 turns this on with it.
constexpr uint64_t kSubmitWindow = 30;
std::atomic<uint64_t> g_pv_submits{0};
std::atomic<uint64_t> g_pv_nudges{0};
std::atomic<uint64_t> g_pv_nudges_dropped{0};

void ReportSubmitWindow() {
  // Read once: this is on the submit path, which runs per producer frame.
  static const bool profile_enabled = profiling::FrameProfile::Enabled();
  const uint64_t n = g_pv_submits.fetch_add(1, std::memory_order_relaxed) + 1;
  const uint64_t nudges = g_pv_nudges.load(std::memory_order_relaxed);
  const uint64_t dropped = g_pv_nudges_dropped.load(std::memory_order_relaxed);
  if (n <= 3) {
    ihs::log::info("[ihs_pv] submit {} (nudges={} dropped={})", n, nudges,
                   dropped);
  } else if (profile_enabled && n % kSubmitWindow == 0) {
    ihs::log::debug(
        "[ihs_pv] submits={} nudges={} dropped={} (a dropped nudge is a submit "
        "the engine was never asked to present)",
        n, nudges, dropped);
  }
}

// Ask the engine for a frame after a producer submits.
//
// A producer renders and submits on its own thread, out of band with Flutter's
// frame pipeline, but a platform-view surface is only composited from inside
// the embedder's PresentLayers callback — which runs when the engine presents a
// frame, and the engine only presents dirty ones. Flutter itself has nothing to
// repaint when just the platform-view content changed, so without this nudge
// the new frame sits unshown until something unrelated (input, a Dart repaint)
// drives a frame, which reads as a frozen view. The backends that scan a
// platform view out on their own vblank loop don't need this, but the nudge is
// harmless there. ScheduleFrame is thread-safe, so it is safe from the
// producer's thread (same reason the software cursor uses it).
//
// Submitting on its own thread also means a submit can land while the view is
// being torn down, and flutter_engine is never cleared on shutdown — a null
// check alone only covers "before the engine started" and would still hand a
// shut-down engine to ScheduleFrame. ~FlutterView latches shutting_down on the
// texture registrar before the engine state is destroyed for exactly this class
// of caller (the same gate the external-texture entry points use), so honor it
// here too.
void ScheduleEngineFrame(void* user_data) {
  auto* state = static_cast<FlutterDesktopEngineState*>(user_data);
  if (state == nullptr || state->flutter_engine == nullptr) {
    g_pv_nudges_dropped.fetch_add(1, std::memory_order_relaxed);
    return;  // submit before the engine is running: nothing to nudge
  }
  if (state->texture_registrar == nullptr ||
      state->texture_registrar->shutting_down.load(std::memory_order_acquire)) {
    g_pv_nudges_dropped.fetch_add(1, std::memory_order_relaxed);
    return;  // tearing down: the engine handle is no longer safe to call
  }
  // Marshal onto the platform thread (#623). ihs_pv_submit is any-thread by
  // contract and producers use that -- but FlutterEngineScheduleFrame is
  // platform-thread-only in the engine, implicitly: it dereferences the
  // shell's fml::WeakPtr<PlatformView>, which checks its creation thread, and
  // Shell::OnPlatformViewScheduleFrame asserts the platform runner outright.
  // Both are FML_DCHECKs, so a release engine never complains and a debug one
  // asserts on the first producer frame; the release hazard is the WeakPtr
  // deref racing platform-view teardown.
  //
  // Posting rather than blocking: the producer's thread carries a decode or
  // render loop and has no business waiting on ours. ScheduleFrame is
  // idempotent -- Animator::RequestFrame coalesces on a semaphore -- so a
  // nudge that lands a beat late, or twice, costs nothing.
  TaskRunner* runner = state->platform_task_runner;
  if (runner == nullptr || runner->GetStrandContext() == nullptr) {
    g_pv_nudges_dropped.fetch_add(1, std::memory_order_relaxed);
    return;  // no runner yet; the next submit nudges
  }
  asio::post(*runner->GetStrandContext(), [state]() {
    // Re-check on the platform thread: teardown may have run while this was
    // queued, and that is the thread which latches it.
    if (state->flutter_engine == nullptr ||
        state->texture_registrar == nullptr ||
        state->texture_registrar->shutting_down.load(
            std::memory_order_acquire)) {
      return;
    }
    g_pv_nudges.fetch_add(1, std::memory_order_relaxed);
    LibFlutterEngine->ScheduleFrame(state->flutter_engine);
  });
}

// A registry-owned PlatformView that fronts an ihs_pv plugin: it holds the
// Where the display's feedback about a view lands (IhsPvCallbacks::presented
// and scanout_hint). Owned apart from the view: the compositor holds it until
// the display has shown a frame, which may be after the view was disposed, so
// the feedback stops by Close() rather than by the view going away.
class PvPresentationSink final : public IPresentationSink {
 public:
  // The plugin's callback, once the factory has filled the callback table.
  // Platform thread.
  void Open(const IhsPvCallbacks& callbacks, void* user_data) {
    const std::lock_guard<std::mutex> lock(mu_);
    // Only a table that reaches the field has it: an older plugin's table
    // ends before it, and the rest of the shell's copy is zero.
    constexpr size_t kReach =
        offsetof(IhsPvCallbacks, presented) + sizeof(callbacks.presented);
    fn_ = callbacks.struct_size >= kReach ? callbacks.presented : nullptr;
    constexpr size_t kHintReach =
        offsetof(IhsPvCallbacks, scanout_hint) + sizeof(callbacks.scanout_hint);
    hint_fn_ =
        callbacks.struct_size >= kHintReach ? callbacks.scanout_hint : nullptr;
    user_data_ = user_data;
  }

  // No more reports, and none still running on return. Called before the
  // plugin's dispose. Platform thread.
  void Close() {
    const std::lock_guard<std::mutex> call(call_mu_);
    const std::lock_guard<std::mutex> lock(mu_);
    fn_ = nullptr;
    hint_fn_ = nullptr;
    seqs_.clear();
    hints_.clear();
  }

  // @p frame (the view's submit counter) was submitted with the producer's
  // @p seq. Any thread.
  void Submitted(const uint64_t frame, const uint64_t seq) {
    const std::lock_guard<std::mutex> lock(mu_);
    if (fn_ == nullptr) {
      return;
    }
    seqs_.emplace_back(frame, seq);
    // Frames the compositor never shows are never reported, so without a
    // bound this grows for a view that is never on screen.
    while (seqs_.size() > kMaxPending) {
      seqs_.pop_front();
    }
  }

  // Display thread.
  void OnPresented(const uint64_t frame,
                   const PresentationTime& when) override {
    // Held across the call, so Close() cannot return while a report is still
    // in the plugin.
    const std::lock_guard<std::mutex> call(call_mu_);
    decltype(fn_) fn = nullptr;
    void* user_data = nullptr;
    uint64_t seq = 0;
    {
      const std::lock_guard<std::mutex> lock(mu_);
      // Each frame once, and never one older than a frame already reported:
      // the same frame is noted every present that composites it, and two
      // outputs may show it.
      if (fn_ == nullptr || frame <= last_frame_) {
        return;
      }
      bool found = false;
      while (!seqs_.empty() && seqs_.front().first <= frame) {
        if (seqs_.front().first == frame) {
          seq = seqs_.front().second;
          found = true;
        }
        seqs_.pop_front();
      }
      // A frame that fell off the bound is not reported under a guessed seq.
      if (!found) {
        return;
      }
      last_frame_ = frame;
      fn = fn_;
      user_data = user_data_;
    }
    fn(user_data, seq, when.ust_ns, when.refresh_ns, when.msc, when.flags);
  }

  // Display thread. The compositor asks every present a layer brings a new
  // frame; the plugin hears only when the answer changes.
  void OnScanoutHint(const uint32_t layer_id,
                     const uint64_t dev,
                     const std::vector<FormatModifierPair>& formats) override {
    const std::lock_guard<std::mutex> call(call_mu_);
    decltype(hint_fn_) fn = nullptr;
    void* user_data = nullptr;
    std::vector<IhsFormatModifier> out;
    {
      const std::lock_guard<std::mutex> lock(mu_);
      if (hint_fn_ == nullptr) {
        return;
      }
      const auto it = hints_.find(layer_id);
      if (formats.empty()) {
        // Nothing to withdraw unless something was hinted.
        if (it == hints_.end()) {
          return;
        }
        hints_.erase(it);
      } else {
        if (it != hints_.end() && it->second.dev == dev &&
            it->second.formats == formats) {
          return;
        }
        // A producer churning layer_ids must not grow this without bound.
        if (it == hints_.end() && hints_.size() >= kMaxHints) {
          hints_.erase(hints_.begin());
        }
        hints_[layer_id] = {dev, formats};
        out.reserve(formats.size());
        for (const auto& [fourcc, modifier] : formats) {
          IhsFormatModifier fm{};
          fm.fourcc = fourcc;
          fm.modifier = modifier;
          out.push_back(fm);
        }
      }
      fn = hint_fn_;
      user_data = user_data_;
    }
    fn(user_data, layer_id, dev, out.data(), out.size());
  }

 private:
  static constexpr size_t kMaxPending = 64;
  static constexpr size_t kMaxHints = 64;
  struct Hint {
    uint64_t dev{0};
    std::vector<FormatModifierPair> formats;
  };

  std::mutex call_mu_;  // held while the plugin is being called
  std::mutex mu_;
  void (*fn_)(void*, uint64_t, uint64_t, uint32_t, uint64_t, uint32_t){nullptr};
  void (*hint_fn_)(void*, uint32_t, uint64_t, const IhsFormatModifier*, size_t){
      nullptr};
  // What each layer was last hinted; a layer missing here has no hint out.
  std::map<uint32_t, Hint> hints_;
  void* user_data_{nullptr};
  uint64_t last_frame_{0};
  std::deque<std::pair<uint64_t, uint64_t>> seqs_;  // (frame, seq)
};

// plugin's IhsPvCallbacks table and per-view state, trampolines the registry's
// platform_view_listener into that table, and is the ICompositorSurface the
// compositor pulls each frame. Submitted dma-bufs are imported into VkImages
// (cached per ring buffer) that GetVulkanImage hands the compositor; before the
// first submit it reports a null image ("nothing to composite this frame").
class IhsPluginView final : public PlatformView, public ICompositorSurface {
 public:
  explicit IhsPluginView(const PlatformViewRegistry::CreateRequest& request)
      : PlatformView(request.id,
                     request.view_type,
                     request.direction,
                     request.left,
                     request.top,
                     request.width,
                     request.height),
        shm_width(Pixels(request.width)),
        shm_height(Pixels(request.height)),
        id_(request.id) {}

  // A view dimension as whole pixels for a buffer: rounded up, and 0 for one
  // no buffer could have.
  static uint32_t Pixels(const double v) {
    return v > 0 && v <= 16384 ? static_cast<uint32_t>(std::ceil(v)) : 0;
  }

  ~IhsPluginView() override;

  // Dispose the plugin and free everything the view holds, leaving it empty:
  // a release the backend still had queued for an earlier frame finds nothing
  // to release. Runs on the platform thread at dispose, and again from the
  // destructor, where it finds nothing left to do.
  void Teardown();

  IhsPluginView(const IhsPluginView&) = delete;
  IhsPluginView& operator=(const IhsPluginView&) = delete;

  // Fire the plugin's dispose callback exactly once. A factory-created view can
  // be torn down either through the registry's dispose path or by its
  // RegisterListener "toggle" (a second create for the same id erases the owned
  // instance), and the plugin's dispose is what stops any producer thread that
  // still holds this view — so both paths must run it before the view's memory
  // is freed, or that thread use-after-frees the view. Platform-thread only.
  void DisposePlugin() {
    if (disposed_) {
      return;
    }
    disposed_ = true;
    // Presentation reports come from the display thread; stop them, and wait
    // out one in progress, before the plugin frees what they would reach.
    presentation_sink->Close();
    if (callbacks.dispose != nullptr) {
      callbacks.dispose(plugin_user_data);
    }
  }

  // Plugin callback table + per-view state, filled by the factory.
  IhsPvCallbacks callbacks{};
  void* plugin_user_data{nullptr};
  // Where the compositor reports frames reaching the screen.
  std::shared_ptr<PvPresentationSink> presentation_sink{
      std::make_shared<PvPresentationSink>()};

  // The backend, so dispose can hand imports to it for a safe deferred free
  // (see ~IhsPluginView). Set by the factory; may be null in headless contexts.
  Backend* backend_{nullptr};

  // Negotiated grant, cached from the host's grant() for the accessors.
  uint32_t granted_kind{IHS_PV_KIND_NONE};
  // The KMS plane this view was scanned out on at the last present, or 0 when
  // it was GL-composited (no plane) that present. Written on the compositor
  // thread via SetScanoutPlane, read on the platform thread via the DRM_PLANE
  // accessor, so it is atomic. Feeds ihs_pv_grant_drm_plane_id.
  std::atomic<uint32_t> drm_plane_id{0};

  // SOFTWARE_SHM (#721). The grant's buffers, or null while the view has no
  // size. Guarded by `mutex`: a submit checks its frame against them on the
  // producer's thread while a resize replaces them on the platform thread.
  bool shm_granted{false};
  std::unique_ptr<ShmSlots> shm;
  // The size the next grant's buffers take: the view's, from create and
  // resize. Platform thread.
  uint32_t shm_width{0};
  uint32_t shm_height{0};
  // When each SOFTWARE_SHM buffer was last sampled, on a clock that ticks per
  // sample; and the clock when the compositor last reported a release fence,
  // which covers every sample before it, since a composite's fence signals
  // after every earlier one. Guarded by `mutex`.
  mutable uint64_t shm_sample_clock{0};
  mutable uint64_t shm_fenced_clock{0};
  mutable std::map<uint32_t, uint64_t> shm_last_sampled;
  // Buffers the view stopped showing whose last sample no reported fence
  // covers yet: released with the next one. Guarded by `mutex`.
  mutable std::vector<uint32_t> shm_superseded;
  // Whether the compositor reports a release fence per composite. The
  // wayland-egl backend does not; there implicit sync on the dma-buf, which the
  // producer's DMA_BUF_IOCTL_SYNC waits on, orders its writes after the reads.
  // Guarded by `mutex`.
  mutable bool release_fences_seen{false};

  // The plugin submits from its own thread while the compositor samples on the
  // raster thread, so `mutex` guards the import block(s) below (Vulkan and/or
  // EGL — exactly one is populated per process).
  mutable std::mutex mutex;

#if IVI_HAVE_VULKAN
  // Imported dma-bufs keyed by the plugin's ring-buffer id — created once per
  // buffer, reused every submit. `current` points at the buffer the plugin most
  // recently submitted (a stable std::map node, so it survives later inserts).
  std::map<uint32_t, DmabufVulkanImporter::ImportedImage> buffers;
  DmabufVulkanImporter::ImportedImage* current{nullptr};
  uint32_t current_layout{VK_IMAGE_LAYOUT_UNDEFINED};
  // The layout a vk_image layer 0 was handed over in (IhsVkImage::layout); 0
  // for an imported dma-buf.
  uint32_t current_handoff_layout{0};
  // Row order of `current`, from its IHS_PV_FRAME_BOTTOM_UP bit.
  bool current_bottom_up{false};

  // The producer's dma-buf kept alive beside the import, so a frame can reach
  // a KMS plane as well as be sampled. The importer consumes the submitted fds
  // (#606), so these are dups taken before it runs, and they live exactly as
  // long as the import they mirror -- same key, retired together. Without them
  // GetDmabuf has nothing to offer on this path, and every platform view is
  // composited however many planes are free.
  struct ScanoutBuffer {
    int fd[4]{-1, -1, -1, -1};
    uint32_t offset[4]{};
    uint32_t stride[4]{};
    uint32_t plane_count{0};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t fourcc{0};
    uint64_t modifier{0};
    bool bottom_up{false};
  };
  std::map<uint32_t, ScanoutBuffer> scanout;
  // Key of the buffer `current` points at, so its scanout twin can be found.
  uint32_t current_buffer_id{0};
  bool current_buffer_valid{false};
  // The submit_seq that made `current` current: its presentation token.
  uint64_t current_frame{0};
#endif

  // Common retire clock for both import paths (incremented on every submit).
  uint64_t submit_seq{0};

  // Ids the producer retired (ihs_pv_retire_buffer) while they were on screen;
  // each is dropped when a later frame supersedes it. Shared by both import
  // paths; mutable because the EGL path drains it from GetGlTextureName.
  // Guarded by `mutex`.
  mutable DeferredRetireSet deferred_retire;

  // Synthesised buffer_id for a plugin whose IhsFrame predates that field, so
  // each of its frames is imported afresh instead of aliasing cache slot 0.
  // Atomic: written on the plugin thread in HostSubmit (outside v->mutex) and,
  // if a view ever sees concurrent submits, the increment must not tear.
  std::atomic<uint32_t> rolling_buffer_id{0};

  // Set once an id has been synthesised (the plugin's IhsFrame predates
  // buffer_id). Synthesised ids never repeat, so the import cache can never
  // reuse them; for such a view the import paths keep only the current import
  // and retire the rest, so the cache stays bounded instead of accumulating a
  // VkImage/GL texture (and its dma-buf) per frame for the producer's lifetime.
  // Atomic: written on the plugin thread (HostSubmit, outside v->mutex) and
  // read on the raster thread (GetGlTextureName / GetVulkanImage, under
  // v->mutex).
  std::atomic<bool> synth_buffer_id{false};

  // The direct-scanout path's view of one layer's frames. Each layer that can
  // reach a plane has one: layer 0 below, and each extra layer its own.
  struct ScanoutOffer {
    // Deliver-once guard: the submit_seq last handed to the plane path. The
    // compositor commits faster than a 30fps producer submits, so a reused
    // overlay layer polls every present; without this it would re-import the
    // same buffer each time, churning AddFB2/retire for no new content. Set
    // when the compositor confirms the frame reached a plane
    // (AckDmabufScanout) or hands its slot back (OnScanoutRelease); a fresh
    // submit bumps submit_seq past it, re-arming delivery.
    uint64_t delivered_seq{0};
    // The submit_seq last handed out, which is not yet the same as delivered:
    // the compositor's import can fail after the hand-off, and a frame that
    // never reached a plane has to be offered again or a producer that does
    // not submit again never returns to scanout. Committed into delivered_seq
    // by AckDmabufScanout (placed) or OnScanoutRelease (given back). Zero when
    // nothing is outstanding.
    uint64_t offered_seq{0};
    // buffer_id of that outstanding offer, so a release for some other slot
    // (a stale retire) does not retire the offer.
    uint32_t offered_buffer_id{0};
  };
  mutable ScanoutOffer offer0;
  // Layer 0's layer_id (ihs_pv_submit_layers), which names its plane.
  uint32_t layer0_id{0};

  // Generation of each retired buffer_id (see
  // ICompositorSurface::Dmabuf::generation); an id missing here is at 0.
  // Bounded, since a producer may never reuse an id and so retire an endless
  // run of them. Forgetting an entry puts its id back at generation 0, which
  // can only cost a reuse of that id a held frame on the plane path while the
  // old framebuffer drains. Guarded by `mutex`.
  std::map<uint32_t, uint32_t> scanout_generation;
  static constexpr size_t kMaxScanoutGenerations = 1024;

  // Generation of @p buffer_id's current dma-buf. Caller holds `mutex`.
  [[nodiscard]] uint32_t GenerationLocked(const uint32_t buffer_id) const {
    const auto it = scanout_generation.find(buffer_id);
    return it == scanout_generation.end() ? 0 : it->second;
  }

  // Move @p buffer_id to its next generation. Caller holds `mutex`.
  void BumpGenerationLocked(const uint32_t buffer_id) {
    if (scanout_generation.size() >= kMaxScanoutGenerations &&
        scanout_generation.count(buffer_id) == 0) {
      scanout_generation.erase(scanout_generation.begin());
    }
    ++scanout_generation[buffer_id];
  }
  // Scanout keys of retired buffers, for TakeRetiredScanoutKeys. Bounded: on a
  // backend with no plane path nothing drains it. Guarded by `mutex`.
  std::vector<std::uintptr_t> retired_scanout_keys;
  static constexpr size_t kMaxRetiredScanoutKeys = 256;

#if IVI_HAVE_VULKAN
  // A resize re-creates a ring slot's dma-buf at a new size, replacing the
  // cached import. The old import can't be destroyed at once — a compositor
  // present command buffer may still bind it. It waits here until enough later
  // submits have gone by that any such frame has retired (frames retire in
  // order; the compositor runs only a few frames deep), then it is destroyed.
  struct RetiredImport {
    DmabufVulkanImporter::ImportedImage image;
    uint64_t reap_at{0};
  };
  std::vector<RetiredImport> retired;
#endif

#if IVI_HAVE_EGL
  // EGL/GL counterpart of the Vulkan import block above, used when the active
  // backend is EGL: the same submitted dma-buf is imported into a GL_TEXTURE_2D
  // (cached per ring buffer) that GetGlTextureName hands the EGL compositor.
  // Exactly one of the Vulkan or EGL block is populated per process (one
  // backend). Guarded by `mutex` like the Vulkan block.
  //
  // Unlike Vulkan, GL import (glGenTextures / glEGLImageTargetTexture2DOES) is
  // GL-context-affine, so it can't run in HostSubmit on the plugin's thread.
  // The producer's frame is stashed in `pending_egl` on submit; the actual
  // import happens lazily in GetGlTextureName, which the EGL compositor calls
  // on the raster thread with the context current. These fields are therefore
  // mutated from the const GetGlTextureName — hence `mutable` (guarded by
  // `mutex`).
  struct PendingEglFrame {
    bool valid{false};
    IhsFrame frame{};  // owns the plane fds until imported / superseded
    // Producer's acquire fence (sync_file fd) for this frame's writes.
    // GetDmabuf hands the DRM scene path a dup for the plane's IN_FENCE_FD and
    // this copy stays owned here; it is closed on a superseding submit, on
    // dispose, or by the GL-fallback wait in GetGlTextureName. -1 when the
    // producer synced before submit.
    int acquire_fence_fd{-1};
    // submit_seq when this frame was stashed. Compared against the layer's
    // ScanoutOffer::delivered_seq to tell a frame the DRM scene path took (its
    // release rides OnScanoutRelease) from one superseded before it was ever
    // scanned out (its release eventfd must be signaled at supersede instead).
    uint64_t stash_seq{0};
    // The producer retired this frame's buffer_id and then submitted it again,
    // possibly for a different dma-buf, so a cached import under the id is
    // stale and must not be reused.
    bool reimport{false};
    // Where the frame lands (ihs_pv_submit_layers); applied at import, so the
    // geometry and the pixels it describes switch together.
    ICompositorSurface::LayerGeometry geom;
    // An image layer (IhsImage): the producer's EGLImage, bound as it is
    // rather than imported from @frame, which then has no planes.
    void* image{nullptr};
    bool image_external{false};
    // Owned copy of the frame's HDR metadata: frame.hdr points at plugin memory
    // we must not retain, so its contents are copied here at submit and
    // frame.hdr nulled. has_hdr is false for SDR frames.
    bool has_hdr{false};
    IhsHdrMetadata hdr{};
  };
  mutable PendingEglFrame pending_egl;
  mutable std::map<uint32_t, EglDmabufImporter::ImportedTexture> buffers_egl;
  mutable EglDmabufImporter::ImportedTexture* current_egl{nullptr};
  // HoldGlFrames: GL texture reads import nothing newer than what is bound.
  bool gl_held{false};
  // Producer buffer_id of the frame current_egl was imported from, for
  // GetGlTextureBufferId. The GL path has no scanout retire to key a release
  // off, so the compositor tells one bound frame from the next by this.
  mutable uint32_t current_egl_buffer_id{0};
  // Row order of the frame current_egl was imported from: true when the
  // producer set IHS_PV_FRAME_BOTTOM_UP, so the compositor samples it flipped
  // rather than the producer blitting it (#718).
  mutable bool current_egl_bottom_up{false};
  // The stash_seq of the frame current_egl was imported from: its
  // presentation token.
  mutable uint64_t current_egl_frame{0};
  struct RetiredEglImport {
    EglDmabufImporter::ImportedTexture texture;
    uint64_t reap_at{0};
  };
  mutable std::vector<RetiredEglImport> retired_egl;
#endif

  // Acquire fence (sync_file fd) for the latest submit, handed to the
  // compositor via TakeAcquireFenceFd. -1 when the producer stalled
  // synchronously. Owned here until taken; closed on the next submit that
  // supersedes it and on dispose.
  int pending_acquire_fd{-1};

  // Release fence (sync_file fd) from the compositor's most recent frame that
  // sampled this view. Polled at dispose so imports are not freed while a
  // compositor frame still binds them. -1 when none yet.
  int release_fence_fd{-1};

  // DRM scene (KMS plane) release path: a per-frame eventfd keyed by the
  // producer's buffer_id. HostSubmit creates one and hands the producer a dup
  // as its release fence; the compositor signals it (OnScanoutRelease) when the
  // plane stops scanning that frame out, so the producer reuses the slot only
  // then. Guarded by `mutex`. Any left over are closed at dispose.
  mutable std::map<uint32_t, int> release_efds;
  // Whether the last submit handed back the compositor's sync_file rather than
  // the per-slot eventfd; drives a one-line log when that changes.
  bool released_with_fence{false};

  // ---- Layers (ihs_pv_submit_layers) --------------------------------------
  //
  // Layer 0 is the frame the single-frame state above holds: an ihs_pv_submit,
  // or the bottom layer of a list. geom0 is the geometry of the frame layer 0
  // is sampling -- set with `current` at submit on Vulkan, and on EGL carried
  // on pending_egl and applied at import -- so the two never draw mismatched.
  mutable ICompositorSurface::LayerGeometry geom0;
  // A submit of 0 layers: nothing is drawn until the next submit.
  bool layer0_hidden{false};

  // The layers above the bottom one, each with its own frame, acquire fence,
  // release and plane offer; imports are shared with layer 0 through the
  // buffer_id-keyed cache. Keyed
  // by layer_id so a layer keeps its state while the list around it changes,
  // and a map because GetLayerGlTexture drops the lock for a fence wait: a
  // concurrent submit can then add or remove layers, and a node must not move
  // underneath it.
  struct ExtraLayer {
    ICompositorSurface::LayerGeometry geom;  // of the frame being sampled
    ScanoutOffer offer;
#if IVI_HAVE_VULKAN
    DmabufVulkanImporter::ImportedImage* current{nullptr};
    uint32_t current_buffer_id{0};
    uint64_t current_frame{0};
    uint32_t layout{VK_IMAGE_LAYOUT_UNDEFINED};
    uint32_t handoff_layout{0};  // as current_handoff_layout
    bool bottom_up{false};       // as current_bottom_up
    int acquire_fd{-1};  // taken by the compositor, like pending_acquire_fd
#endif
#if IVI_HAVE_EGL
    PendingEglFrame pending;
    EglDmabufImporter::ImportedTexture* current_egl{nullptr};
    uint32_t current_egl_buffer_id{0};
    bool current_egl_bottom_up{false};
    uint64_t current_egl_frame{0};
#endif
  };
  mutable std::map<uint32_t, ExtraLayer> extra_layers;
  std::vector<uint32_t> extra_order;  // layer_ids, bottom to top

  // The extra layer drawn at index @p index (1-based over layer 0), or null.
  // Caller holds `mutex`.
  [[nodiscard]] ExtraLayer* ExtraAtLocked(const size_t index) const {
    if (index == 0 || index > extra_order.size()) {
      return nullptr;
    }
    const auto it = extra_layers.find(extra_order[index - 1]);
    return it == extra_layers.end() ? nullptr : &it->second;
  }

  // Drop every extra layer: a submit of a new list without them, a plain
  // ihs_pv_submit, or 0 layers. Caller holds `mutex`.
  void ClearExtraLayersLocked();

  // ICompositorSurface — a Vulkan producer (no backing store, no GL texture).
  bool OnCreateBackingStore(const FlutterBackingStoreConfig*,
                            FlutterBackingStore*) override {
    return false;
  }
  bool OnCollectBackingStore(const FlutterBackingStore*) override {
    return true;
  }
  bool OnPresent(const FlutterLayer*) override { return true; }
  [[nodiscard]] FlutterPlatformViewIdentifier GetIdentifier() const override {
    return id_;
  }
  void OnResize(int32_t, int32_t) override {}

  // The compositor reports the KMS plane this view scanned out on this present
  // (0 == GL-composited). Stored for the DRM_PLANE grant accessor. Compositor
  // thread; the field is atomic.
  void SetScanoutPlane(uint32_t plane_id) override {
    drm_plane_id.store(plane_id, std::memory_order_relaxed);
  }

#if IVI_HAVE_EGL
  // Persisted HDR metadata (from the last submit), so the compositor holds the
  // connector's HDR_OUTPUT_METADATA steady while this view is on screen even on
  // presents with no fresh frame. Compositor thread; guarded like the frame.
  // EGL-only: the persisted HDR rides pending_egl, and the DRM scene path (the
  // sole consumer) is EGL-backed. In Vulkan-only builds the base
  // ICompositorSurface::GetHdrMetadata default (false) applies.
  [[nodiscard]] bool GetHdrMetadata(
      ICompositorSurface::Dmabuf::HdrMetadata* out) const override {
    const std::lock_guard<std::mutex> lock(mutex);
    if (!pending_egl.valid || !pending_egl.has_hdr) {
      return false;
    }
    const IhsHdrMetadata& h = pending_egl.hdr;
    out->transfer = h.transfer;
    for (int i = 0; i < 3; ++i) {
      out->display_primaries_x[i] = h.display_primaries_x[i];
      out->display_primaries_y[i] = h.display_primaries_y[i];
    }
    out->white_point_x = h.white_point_x;
    out->white_point_y = h.white_point_y;
    out->max_display_mastering_luminance = h.max_display_mastering_luminance;
    out->min_display_mastering_luminance = h.min_display_mastering_luminance;
    out->max_content_light_level = h.max_content_light_level;
    out->max_frame_average_light_level = h.max_frame_average_light_level;
    return true;
  }
#endif  // IVI_HAVE_EGL

#if IVI_HAVE_VULKAN
  // The compositor samples the most recently submitted buffer. Null until the
  // first frame arrives — the compositor treats that as "nothing this frame".
  [[nodiscard]] void* GetVulkanImage(int32_t* width,
                                     int32_t* height) const override {
    const std::lock_guard<std::mutex> lock(mutex);
    if (current == nullptr || current->image == VK_NULL_HANDLE) {
      return nullptr;
    }
    ShmSampledLocked(current_buffer_id);
    if (width != nullptr) {
      *width = static_cast<int32_t>(current->width);
    }
    if (height != nullptr) {
      *height = static_cast<int32_t>(current->height);
    }
    return reinterpret_cast<void*>(current->image);
  }
  [[nodiscard]] uint32_t GetVulkanImageFormat() const override {
    const std::lock_guard<std::mutex> lock(mutex);
    return current != nullptr ? static_cast<uint32_t>(current->format) : 0;
  }
  // Model/range are meaningful only for a YUV image; for an RGB one return the
  // interface default (0) rather than the ImportedImage field, so the reported
  // values match the ICompositorSurface contract and nothing keys off a stray
  // narrow-range/601 default on a frame that is never sampled through a
  // conversion.
  [[nodiscard]] uint32_t GetVulkanYcbcrModel() const override {
    const std::lock_guard<std::mutex> lock(mutex);
    return current != nullptr && current->yuv
               ? static_cast<uint32_t>(current->ycbcr_model)
               : 0;
  }
  [[nodiscard]] uint32_t GetVulkanYcbcrRange() const override {
    const std::lock_guard<std::mutex> lock(mutex);
    return current != nullptr && current->yuv
               ? static_cast<uint32_t>(current->ycbcr_range)
               : 0;
  }
  [[nodiscard]] uint32_t GetVulkanImageLayout() const override {
    const std::lock_guard<std::mutex> lock(mutex);
    return current_layout;
  }
  void SetVulkanImageLayout(uint32_t layout) override {
    const std::lock_guard<std::mutex> lock(mutex);
    current_layout = layout;
  }
#endif

#if IVI_HAVE_EGL
  // GL seam consumed by the EGL backends (wayland-egl / drm-kms-egl). Imports
  // any frame stashed by HostSubmit into a GL_TEXTURE_2D on this (raster)
  // thread — the GL context is current here — then returns it. 0 until the
  // first frame. Defined out of line (needs g_egl_importer + CloseFrameFds).
  [[nodiscard]] uint32_t GetGlTextureName() const override;
  [[nodiscard]] bool TextureIsExternalOes() const override {
    const std::lock_guard<std::mutex> lock(mutex);
    return current_egl != nullptr && current_egl->external;
  }
  [[nodiscard]] int32_t GetGlTextureWidth() const override {
    const std::lock_guard<std::mutex> lock(mutex);
    return current_egl != nullptr ? static_cast<int32_t>(current_egl->width)
                                  : 0;
  }
  [[nodiscard]] int32_t GetGlTextureHeight() const override {
    const std::lock_guard<std::mutex> lock(mutex);
    return current_egl != nullptr ? static_cast<int32_t>(current_egl->height)
                                  : 0;
  }
  // An imported dma-buf is top-first (row 0 is the top) unless its producer
  // said otherwise, so the EGL compositor must V-flip when sampling into its
  // bottom-first framebuffer. Describes layer 0, which is the layer this
  // per-surface accessor is about; the per-layer path reads the same field.
  [[nodiscard]] bool TextureIsTopFirst() const override {
    const std::lock_guard<std::mutex> lock(mutex);
    return !current_egl_bottom_up;
  }

#endif  // IVI_HAVE_EGL

  [[nodiscard]] size_t GetLayerCount() const override {
    const std::lock_guard<std::mutex> lock(mutex);
    return layer0_hidden ? 0 : 1 + extra_order.size();
  }

#if IVI_HAVE_VULKAN
  [[nodiscard]] VulkanLayerImage GetLayerVulkanImage(
      const size_t index) const override {
    const std::lock_guard<std::mutex> lock(mutex);
    VulkanLayerImage out;
    const DmabufVulkanImporter::ImportedImage* img = nullptr;
    if (index == 0) {
      if (layer0_hidden) {
        return out;
      }
      img = current;
      out.geometry = geom0;
      out.frame = current_frame;
      out.handoff_layout = current_handoff_layout;
      out.top_first = !current_bottom_up;
      if (img != nullptr) {
        ShmSampledLocked(current_buffer_id);
      }
    } else if (const ExtraLayer* x = ExtraAtLocked(index); x != nullptr) {
      img = x->current;
      out.geometry = x->geom;
      out.frame = x->current_frame;
      out.handoff_layout = x->handoff_layout;
      out.top_first = !x->bottom_up;
    }
    if (img == nullptr || img->image == VK_NULL_HANDLE) {
      return out;
    }
    out.image = reinterpret_cast<void*>(img->image);
    out.width = static_cast<int32_t>(img->width);
    out.height = static_cast<int32_t>(img->height);
    out.format = static_cast<uint32_t>(img->format);
    out.ycbcr_model = img->yuv ? static_cast<uint32_t>(img->ycbcr_model) : 0;
    out.ycbcr_range = img->yuv ? static_cast<uint32_t>(img->ycbcr_range) : 0;
    return out;
  }
  [[nodiscard]] uint32_t GetLayerVulkanImageLayout(
      const size_t index) const override {
    const std::lock_guard<std::mutex> lock(mutex);
    if (index == 0) {
      return current_layout;
    }
    const ExtraLayer* x = ExtraAtLocked(index);
    return x != nullptr ? x->layout : 0;
  }
  void SetLayerVulkanImageLayout(const size_t index,
                                 const uint32_t layout) override {
    const std::lock_guard<std::mutex> lock(mutex);
    if (index == 0) {
      current_layout = layout;
    } else if (ExtraLayer* x = ExtraAtLocked(index); x != nullptr) {
      x->layout = layout;
    }
  }
  [[nodiscard]] int TakeLayerAcquireFenceFd(const size_t index) override {
    const std::lock_guard<std::mutex> lock(mutex);
    int* slot = nullptr;
    if (index == 0) {
      slot = &pending_acquire_fd;
    } else if (ExtraLayer* x = ExtraAtLocked(index); x != nullptr) {
      slot = &x->acquire_fd;
    }
    if (slot == nullptr) {
      return -1;
    }
    const int fd = *slot;
    *slot = -1;
    return fd;
  }
#endif  // IVI_HAVE_VULKAN

#if IVI_HAVE_EGL
  // Defined out of line: it imports through g_egl_importer.
  [[nodiscard]] GlLayerTexture GetLayerGlTexture(size_t index) const override;

  // Where the frame a layer is about to import lives, re-found after every
  // time the lock was dropped (see ImportPendingEglLocked).
  struct EglSlot {
    PendingEglFrame* pending{nullptr};
    EglDmabufImporter::ImportedTexture** current{nullptr};
    uint32_t* current_id{nullptr};
    uint64_t* current_frame{nullptr};
    // Row order of the frame now current, from its IHS_PV_FRAME_BOTTOM_UP bit.
    bool* current_bottom_up{nullptr};
    ICompositorSurface::LayerGeometry* geom{nullptr};
  };
  // Import the frame a layer has waiting, if any, and make it the layer's
  // current texture: wait out its acquire fence, reuse or create the import,
  // and apply its geometry. @p resolve fills an EglSlot for the layer and
  // returns false when the layer is gone; it is called again whenever the lock
  // has been dropped, because a concurrent submit may have replaced or removed
  // the layer meanwhile. Raster thread, GL context current; caller holds
  // @p lock.
  template <typename Resolve>
  void ImportPendingEglLocked(std::unique_lock<std::mutex>& lock,
                              const Resolve& resolve) const;
#endif  // IVI_HAVE_EGL

// The direct-scanout seam is not EGL's alone: a Vulkan backend places the same
// producer buffers on the same planes. Guarding it on IVI_HAVE_EGL left a
// Vulkan-only build with the base class's "cannot scan out", so every platform
// view composited however many planes were free.
#if IVI_HAVE_VULKAN || IVI_HAVE_EGL
  // Direct-scanout seam for the DRM compositor: expose a layer's latest
  // submitted frame as a dma-buf so it can be placed on a KMS plane instead of
  // being composited. Hands back *dups* of the frame's fds, owned by the
  // caller: duping under the lock keeps them valid even if a concurrent submit
  // supersedes and closes the originals before the compositor imports them.
  // The compositor plane-routes XOR composites a given surface per present, so
  // the two paths don't both consume a frame. Producers submit top-down
  // pixels (no REFLECT_Y), so the plane scans the buffer out as-is.
  //
  // On EGL a composite of a frame imports it (GetGlTextureName), which
  // consumes it, so the frame is not offered to a plane after that until the
  // producer submits again. A continuous producer resumes direct scanout on
  // its next submit; a static one stays composited (still correct, just not
  // zero-copy) until it resubmits.

  // One layer, as the offer path reads it. Caller holds `mutex`.
  struct LayerRef {
    ScanoutOffer* offer{nullptr};
    uint32_t layer_id{0};
    uint32_t buffer_id{0};
    uint64_t frame{0};  // presentation token of the frame on offer
    // A frame submitted and not yet taken by the plane path.
    bool fresh{false};
    ICompositorSurface::LayerGeometry geom;
    uint32_t width{0};
    uint32_t height{0};
    int acquire_fd{-1};  // borrowed; an offer hands out a dup
#if IVI_HAVE_VULKAN
    bool vulkan{false};  // imported at submit, scanout dups in `scanout`
#endif
#if IVI_HAVE_EGL
    const PendingEglFrame* pending{nullptr};  // the stashed frame on offer
#endif
  };

  // Resolve layer @p index (0 = the bottom). False when there is no such layer
  // or nothing has been submitted for it. Caller holds `mutex`.
  bool ResolveLayerLocked(const size_t index, LayerRef* ref) const {
    if (layer0_hidden) {
      return false;
    }
    ExtraLayer* x = nullptr;
    if (index == 0) {
      ref->offer = &offer0;
      ref->layer_id = layer0_id;
    } else {
      x = ExtraAtLocked(index);
      if (x == nullptr) {
        return false;
      }
      ref->offer = &x->offer;
      ref->layer_id = extra_order[index - 1];
    }
    const bool undelivered = ref->offer->delivered_seq != submit_seq;
#if IVI_HAVE_VULKAN
    const DmabufVulkanImporter::ImportedImage* img =
        x == nullptr ? current : x->current;
    if (img != nullptr) {
      ref->vulkan = true;
      ref->buffer_id = x == nullptr ? current_buffer_id : x->current_buffer_id;
      ref->frame = x == nullptr ? current_frame : x->current_frame;
      ref->geom = x == nullptr ? geom0 : x->geom;
      ref->width = img->width;
      ref->height = img->height;
      ref->acquire_fd = x == nullptr ? pending_acquire_fd : x->acquire_fd;
      ref->fresh = undelivered;
      return true;
    }
#endif
#if IVI_HAVE_EGL
    const PendingEglFrame& pending = x == nullptr ? pending_egl : x->pending;
    if (pending.valid) {
      ref->pending = &pending;
      ref->buffer_id = pending.frame.buffer_id;
      ref->frame = pending.stash_seq;
      ref->geom = pending.geom;
      ref->width = pending.frame.width;
      ref->height = pending.frame.height;
      ref->acquire_fd = pending.acquire_fence_fd;
      ref->fresh = undelivered;
      return true;
    }
    // Already imported for a composite: placeable, but not offered again.
    const EglDmabufImporter::ImportedTexture* tex =
        x == nullptr ? current_egl : x->current_egl;
    if (tex != nullptr) {
      ref->buffer_id =
          x == nullptr ? current_egl_buffer_id : x->current_egl_buffer_id;
      ref->geom = x == nullptr ? geom0 : x->geom;
      ref->width = tex->width;
      ref->height = tex->height;
      return true;
    }
#endif
    (void)undelivered;
    return false;
  }

  // How many layers show @p id. Caller holds `mutex`.
  [[nodiscard]] size_t LayersShowingLocked(const uint32_t id) const {
    size_t n = 0;
    const size_t count = 1 + extra_order.size();
    for (size_t i = 0; i < count; ++i) {
      LayerRef r;
      if (ResolveLayerLocked(i, &r) && r.buffer_id == id) {
        ++n;
      }
    }
    return n;
  }

  // Hand @p ref's frame to the plane path, once. Caller holds `mutex`.
  DmabufState OfferLayerLocked(const LayerRef& ref, Dmabuf* out) const {
    if (!ref.fresh) {
      return DmabufState::kNoNewFrame;
    }
    if constexpr (!kScanoutKeyHasGeneration) {
      // No room in a key for the generation, so a reused id would reach the
      // plane under its old memory's key. Composite it instead.
      if (GenerationLocked(ref.buffer_id) != 0) {
        return DmabufState::kNotScanoutCapable;
      }
    }
#if IVI_HAVE_VULKAN
    // The frame was imported at submit and its fds consumed, so what a plane
    // can be given is the dup retained beside that import rather than a
    // stashed frame.
    if (ref.vulkan) {
      const auto sit = scanout.find(ref.buffer_id);
      if (sit == scanout.end() || sit->second.plane_count == 0) {
        // Imported but not dup'd -- a producer whose fds could not be
        // duplicated. New content exists and cannot be scanned out, which is
        // exactly what the composite fallback is for.
        return DmabufState::kNotScanoutCapable;
      }
      const ScanoutBuffer& sb = sit->second;
      if (SeparateSandPlanes(sb.modifier, sb.fd, sb.plane_count)) {
        return DmabufState::kNotScanoutCapable;
      }
      int duped[4] = {-1, -1, -1, -1};
      for (uint32_t i = 0; i < sb.plane_count; ++i) {
        duped[i] = sb.fd[i] >= 0 ? ::dup(sb.fd[i]) : -1;
        if (duped[i] < 0) {
          for (uint32_t j = 0; j < i; ++j) {
            ::close(duped[j]);
          }
          return DmabufState::kNotScanoutCapable;
        }
      }
      *out = Dmabuf{};
      out->width = sb.width;
      out->height = sb.height;
      out->fourcc = sb.fourcc;
      out->modifier = sb.modifier;
      out->bottom_up = sb.bottom_up;
      out->plane_count = sb.plane_count;
      for (uint32_t i = 0; i < sb.plane_count; ++i) {
        out->fd[i] = duped[i];
        out->offset[i] = sb.offset[i];
        out->stride[i] = sb.stride[i];
      }
      out->buffer_id = ref.buffer_id;
      out->generation = GenerationLocked(ref.buffer_id);
      out->frame = ref.frame;
      // The acquire fence is the producer's, and the compositor lowers it to
      // the plane's IN_FENCE_FD. dup: the layer's copy stays ours, and the
      // blend path may still want it if this frame ends up composited.
      out->acquire_fence_fd = ref.acquire_fd >= 0 ? ::dup(ref.acquire_fd) : -1;
      ref.offer->offered_seq = submit_seq;
      ref.offer->offered_buffer_id = ref.buffer_id;
      return DmabufState::kFrame;
    }
#endif
#if IVI_HAVE_EGL
    if (ref.pending == nullptr) {
      return DmabufState::kNoNewFrame;
    }
    const IhsFrame& f = ref.pending->frame;
    // From here on there *is* a new frame, so every remaining bail-out is a
    // frame that cannot be scanned out rather than an absent one. Saying so
    // lets the compositor composite the new content instead of holding the
    // plane on the last scannable frame.
    if (f.plane_count == 0 || f.plane_fd[0] < 0) {
      return DmabufState::kNotScanoutCapable;
    }
    // Per-plane fds. A single-handle frame (v4l2/libcamera/Chromium) repeats
    // one fd across planes with distinct offsets; a multi-handle frame (e.g.
    // rpi-hevc-dec, which exports the Y and C planes as separate dma-bufs)
    // carries a distinct fd per plane. Dup each so the caller owns its copies;
    // AddFB2 resolves each to a GEM handle, so both layouts scan out -- but for
    // Broadcom SAND on separate buffers, which scans out green
    // (SeparateSandPlanes). Clamp to the 4 planes the descriptor holds (a DRM
    // fourcc has at most 4).
    const uint32_t np = f.plane_count < 4 ? f.plane_count : 4;
    for (uint32_t i = 0; i < np; ++i) {
      if (f.plane_fd[i] < 0) {
        // A plane without a handle can't be scanned out.
        return DmabufState::kNotScanoutCapable;
      }
    }
    if (SeparateSandPlanes(f.format.modifier, f.plane_fd, np)) {
      return DmabufState::kNotScanoutCapable;
    }
    int duped[4] = {-1, -1, -1, -1};
    for (uint32_t i = 0; i < np; ++i) {
      duped[i] = ::dup(f.plane_fd[i]);
      if (duped[i] < 0) {
        for (uint32_t j = 0; j < i; ++j) {
          ::close(duped[j]);
        }
        // Transient (fd exhaustion), not a property of the frame -- and the
        // frame is not marked delivered, so the next present retries the dup on
        // the same buffer. Report it as "no new frame" so the plane holds for
        // one present and self-heals, rather than dropping the whole frame to
        // GL over a failure that is likely gone by the next commit.
        return DmabufState::kNoNewFrame;
      }
    }
    *out = Dmabuf{};
    for (uint32_t i = 0; i < np; ++i) {
      out->fd[i] = duped[i];  // owned by the caller
    }
    out->fourcc = f.format.fourcc;
    out->modifier = f.format.modifier;
    out->bottom_up = (f.flags & IHS_PV_FRAME_BOTTOM_UP) != 0;
    out->color_space = f.color_space;  // YUV colorimetry for the plane CSC
    out->color_range = f.color_range;
    // HDR metadata is not carried per-frame on the Dmabuf: the DRM scene path
    // reads the view's persisted metadata via GetHdrMetadata (steady across
    // reuse presents) rather than the deliver-once frame.
    out->width = f.width;
    out->height = f.height;
    out->plane_count = np;
    out->buffer_id = f.buffer_id;  // the compositor hands it back on release
    out->generation = GenerationLocked(f.buffer_id);
    out->frame = ref.frame;
    for (uint32_t i = 0; i < np; ++i) {
      out->offset[i] = f.plane_offset[i];
      out->stride[i] = f.plane_stride[i];
    }
    // Explicit sync: hand the producer's acquire fence to the DRM scene path,
    // which wires it to the plane's IN_FENCE_FD (or CPU-waits as a fallback).
    // Per the ICompositorSurface::Dmabuf contract the surface keeps ownership
    // and the compositor gets a dup; retaining it here also lets the GL-texture
    // fallback still wait on the fence if this present later falls back after
    // the offer. The surface's copy is closed on the next superseding submit,
    // on dispose, or by the fallback wait. -1 when the producer synced before
    // submit.
    out->acquire_fence_fd = -1;
    if (ref.acquire_fd >= 0) {
      out->acquire_fence_fd = ::dup(ref.acquire_fd);
      if (out->acquire_fence_fd < 0) {
        // Fall back to implicit sync for this frame; log so it's diagnosable.
        ihs::log::warn(
            "[ihs_pv] dup(acquire_fence) failed (errno={}); implicit sync "
            "this frame",
            errno);
      }
    }
    // An older offer still open, for a frame since superseded, was abandoned.
    AbandonStaleOfferLocked(*ref.offer, f.buffer_id);
    // Offered, not delivered. The compositor commits this by acking the frame
    // onto a plane, or retires it by handing the slot back; until one of those
    // the frame stays eligible, so an import that fails downstream can retry.
    ref.offer->offered_seq = submit_seq;
    ref.offer->offered_buffer_id = f.buffer_id;
    return DmabufState::kFrame;
#else
    return DmabufState::kNoNewFrame;
#endif
  }

  // The single-layer form: layer 0 drawn whole, or nothing. A plane takes one
  // buffer drawn across the whole view here, so a new frame of anything more
  // -- layers above the bottom one, or a bottom layer cropped, placed or
  // rotated -- is reported as not scanout-capable and the view is composited.
  [[nodiscard]] DmabufState GetDmabuf(Dmabuf* out) const override {
    const std::lock_guard<std::mutex> lock(mutex);
    LayerRef ref;
    if (out == nullptr || !ResolveLayerLocked(0, &ref)) {
      return DmabufState::kNoNewFrame;
    }
    // SOFTWARE_SHM buffers are always composited: their release follows the
    // composite's fence, and a plane would hold them past it.
    if (shm_granted || !extra_order.empty() || !ref.geom.IsWhole()) {
      return ref.fresh ? DmabufState::kNotScanoutCapable
                       : DmabufState::kNoNewFrame;
    }
    return OfferLayerLocked(ref, out);
  }

  [[nodiscard]] DmabufState GetLayerDmabuf(const size_t index,
                                           LayerDmabuf* out) const override {
    const std::lock_guard<std::mutex> lock(mutex);
    LayerRef ref;
    if (out == nullptr || !ResolveLayerLocked(index, &ref)) {
      return DmabufState::kNoNewFrame;
    }
    out->layer_id = ref.layer_id;
    out->geometry = ref.geom;
    out->buffer_width = ref.width;
    out->buffer_height = ref.height;
    if (shm_granted) {
      return ref.fresh ? DmabufState::kNotScanoutCapable
                       : DmabufState::kNoNewFrame;
    }
    // One buffer in two layers has one release, and two planes would each
    // report it, the first while the second still scans it out.
    if (ref.fresh && LayersShowingLocked(ref.buffer_id) > 1) {
      return DmabufState::kNotScanoutCapable;
    }
    return OfferLayerLocked(ref, &out->dmabuf);
  }

  [[nodiscard]] std::vector<std::uintptr_t> TakeRetiredScanoutKeys() override {
    const std::lock_guard<std::mutex> lock(mutex);
    std::vector<std::uintptr_t> out;
    out.swap(retired_scanout_keys);
    return out;
  }
#endif  // IVI_HAVE_VULKAN || IVI_HAVE_EGL

#if IVI_HAVE_EGL
#endif

  // The image is an imported dma-buf the plugin rewrites; the compositor
  // acquires it from VK_QUEUE_FAMILY_EXTERNAL each frame rather than using the
  // once-only transition for a compositor-owned image.
  [[nodiscard]] bool NeedsExternalQueueAcquire() const override { return true; }

  // Hand the compositor the acquire fence for the current buffer, transferring
  // ownership. -1 when the producer stalled synchronously (no wait needed).
  [[nodiscard]] int TakeAcquireFenceFd() override {
    const std::lock_guard<std::mutex> lock(mutex);
    const int fd = pending_acquire_fd;
    pending_acquire_fd = -1;
    return fd;
  }

  // Store the compositor's release fence for this view; it supersedes any
  // previous one (the newest frame's completion implies the older).
  void SetReleaseFenceFd(int fd) override {
    const std::lock_guard<std::mutex> lock(mutex);
    release_fences_seen = true;
    shm_fenced_clock = shm_sample_clock;
    ReleaseShmSupersededLocked(fd);
    if (release_fence_fd >= 0) {
      close(release_fence_fd);
    }
    release_fence_fd = fd;
  }

  // Defined out of line: it exports the fence through g_egl_importer, which is
  // declared below this class.
  void PublishGlReleaseFence() override;

  // Producer buffer_id of the frame currently bound as a GL texture. Raster
  // thread, same as GetGlTextureName.
  //
  // Guarded: current_egl only exists under IVI_HAVE_EGL, and this accessor sits
  // outside that block because it is part of the generic surface interface. A
  // Vulkan-only build has no GL texture to name, so 0 is the honest answer --
  // the compositor's GL-composite path that consumes this is not built there
  // either.
  [[nodiscard]] uint32_t GetGlTextureBufferId() const override {
#if IVI_HAVE_EGL
    const std::lock_guard<std::mutex> lock(mutex);
    return current_egl != nullptr ? current_egl_buffer_id : 0;
#else
    return 0;
#endif
  }
  [[nodiscard]] uint64_t GetGlTextureFrame() const override {
#if IVI_HAVE_EGL
    const std::lock_guard<std::mutex> lock(mutex);
    return current_egl != nullptr ? current_egl_frame : 0;
#else
    return 0;
#endif
  }

  [[nodiscard]] std::shared_ptr<IPresentationSink> GetPresentationSink()
      const override {
    return presentation_sink;
  }

  // The DRM scene path retired this frame; wake the producer's release fence
  // for its ring slot. Compositor thread.
  void OnScanoutRelease(uint32_t buffer_id) override {
    const std::lock_guard<std::mutex> lock(mutex);
    // Terminal for an outstanding offer: the slot goes back to the producer,
    // which may overwrite it, so the frame must not be offered again.
    RetireOffer(buffer_id);
    SignalRelease(buffer_id);
  }

  // The plane path's release, naming the generation that left the plane. A
  // release for an older generation of a reused id is for memory the producer
  // already retired -- the retire answered its release -- so it must not hand
  // back the id's current frame. Compositor thread.
  void OnScanoutKeyRelease(const std::uintptr_t key) override {
    const std::lock_guard<std::mutex> lock(mutex);
    const uint32_t buffer_id = ScanoutKeyBufferId(key);
    if (key != ScanoutKey(buffer_id, GenerationLocked(buffer_id))) {
      return;
    }
    RetireOffer(buffer_id);
    SignalRelease(buffer_id);
  }

  // The compositor placed the offered frame on a plane. Commit the
  // deliver-once guard, which until now was only provisional. Compositor
  // thread.
  void AckDmabufScanout(uint32_t buffer_id) override {
    const std::lock_guard<std::mutex> lock(mutex);
    RetireOffer(buffer_id);
  }

  // Whether anything has been produced for this view yet: a frame waiting to
  // be taken, or one already imported for GL. Distinguishes a producer that
  // has not started from one that is merely idle. Any thread.
  [[nodiscard]] bool HasContent() const override {
    const std::lock_guard<std::mutex> lock(mutex);
#if IVI_HAVE_VULKAN
    if (current != nullptr && current->image != VK_NULL_HANDLE) {
      return true;
    }
#endif
#if IVI_HAVE_EGL
    if (pending_egl.valid || current_egl != nullptr) {
      return true;
    }
#endif
    return !extra_order.empty();
  }

  void HoldGlFrames(const bool hold) override {
#if IVI_HAVE_EGL
    const std::lock_guard<std::mutex> lock(mutex);
    gl_held = hold;
#else
    (void)hold;
#endif
  }

  // Close out the outstanding offer for `buffer_id`, whether it was placed or
  // given back -- both mean the frame will not be offered again. Offers are
  // per layer, and a buffer is offered by at most one layer at a time (see
  // GetLayerDmabuf), so whichever layer holds it is the one. A release for
  // any other slot is a stale retire and leaves the offers alone. Caller holds
  // `mutex`.
  void RetireOffer(uint32_t buffer_id) const {
    const auto retire = [buffer_id](ScanoutOffer& o) {
      if (o.offered_seq == 0 || o.offered_buffer_id != buffer_id) {
        return;
      }
      o.delivered_seq = o.offered_seq;
      o.offered_seq = 0;
      o.offered_buffer_id = 0;
    };
    retire(offer0);
    for (auto& [layer_id, x] : extra_layers) {
      retire(x.offer);
    }
  }

  // Answer an offer the compositor took and never answered -- neither placed
  // nor released -- once a different frame is going to screen instead. That
  // happens when a present drops its frame (GL fallback on a secondary
  // output), a GL import fails, or GL fallback is latched and nothing asks for
  // the dma-buf any more. Deliberately leaving an offer open to have it
  // re-offered (a pool swap that failed) re-offers the same buffer, which
  // @p keep_id spares.
  //
  // A superseding submit cannot release an open offer's frame itself: the
  // compositor may be importing it at that moment. By the time the compositor
  // offers or imports something newer for the same layer it has finished with
  // the old offer, so this is the first point the release is safe -- and
  // without it the producer waits out its release timeout on that buffer.
  // Caller holds `mutex`.
  void AbandonStaleOfferLocked(ScanoutOffer& offer,
                               const uint32_t keep_id) const {
    if (offer.offered_seq == 0 || offer.offered_buffer_id == keep_id) {
      return;
    }
    const uint32_t id = offer.offered_buffer_id;
    offer.delivered_seq = offer.offered_seq;
    offer.offered_seq = 0;
    offer.offered_buffer_id = 0;
    SignalRelease(id);
  }

#if IVI_HAVE_EGL
  // Whether a stashed frame being superseded (or dropped with its layer) is
  // this side's to release. Not when it is on a plane, where the plane path's
  // release will do it, and not while an offer of it is open: the compositor
  // owes an ack or a release either way, and releasing here would hand the
  // slot back to the producer mid-import, with the producer by definition
  // writing a new frame right now.
  //
  // `delivered_seq` moves only when the compositor acks the frame onto a
  // plane or hands its slot back, so it does mean "reached a plane" (#332).
  // The `!on_a_plane` arm is the belt-and-braces half: a compositor that
  // takes a frame and answers neither would otherwise leave the producer
  // waiting out an eventfd that never fires. SignalRelease is idempotent, so
  // releasing a slot twice costs nothing. drm_plane_id is 0 exactly when the
  // last present composited this view (SetScanoutPlane(0)), which is the case
  // where no retire is coming. Caller holds `mutex`.
  [[nodiscard]] bool OwnsSupersededReleaseLocked(
      const ScanoutOffer& offer,
      const PendingEglFrame& pending) const {
    const bool on_a_plane = drm_plane_id.load(std::memory_order_relaxed) != 0;
    const bool offer_outstanding =
        offer.offered_seq != 0 && offer.offered_seq >= pending.stash_seq;
    return !offer_outstanding &&
           (offer.delivered_seq < pending.stash_seq || !on_a_plane);
  }
#endif

  // Signal and drop the release eventfd for `buffer_id` (a no-op if there is
  // none). Writing wakes the producer's poll on its dup; closing our copy
  // retires it. Caller holds `mutex`.
  void SignalRelease(uint32_t buffer_id) const {
    const auto it = release_efds.find(buffer_id);
    if (it == release_efds.end()) {
      return;
    }
    // Should never fail for a live, blocking eventfd with a small counter, but
    // if it did the producer would stall forever on its dup with no clue why --
    // so log rather than swallow it.
    if (eventfd_write(it->second, 1) != 0) {
      ihs::log::warn(
          "[ihs_pv] eventfd_write(release bid={}) failed (errno={}); producer "
          "may stall on this ring slot",
          buffer_id, errno);
    }
    close(it->second);
    release_efds.erase(it);
  }

#if IVI_HAVE_EGL
  // Drop the GL import cached for `id` (it is destroyed on the raster thread
  // once the reap margin has passed) and wake and forget the slot's release
  // eventfd. Caller holds `mutex`.
  void RetireEglImportLocked(uint32_t id) const;
  // Drop the GL import cached for `id` without touching its release eventfd:
  // for an import replaced by a newer frame under the same id (a resize, or a
  // re-used retired id), whose eventfd already belongs to that newer frame.
  // Caller holds `mutex`.
  void DropEglImportLocked(uint32_t id) const;

  // True while `id` is the frame waiting to be imported or the one being
  // sampled. Caller holds `mutex`.
  [[nodiscard]] bool OnScreenEglLocked(const uint32_t id) const {
    if ((pending_egl.valid && pending_egl.frame.buffer_id == id) ||
        (current_egl != nullptr && current_egl_buffer_id == id)) {
      return true;
    }
    return std::any_of(
        extra_layers.begin(), extra_layers.end(), [id](const auto& entry) {
          const ExtraLayer& x = entry.second;
          return (x.pending.valid && x.pending.frame.buffer_id == id) ||
                 (x.current_egl != nullptr && x.current_egl_buffer_id == id);
        });
  }
#endif

  // A composite is about to sample SOFTWARE_SHM buffer @id. Caller holds
  // `mutex`.
  void ShmSampledLocked(const uint32_t id) const {
    if (shm_granted) {
      shm_last_sampled[id] = ++shm_sample_clock;
    }
  }

  // A SOFTWARE_SHM view stopped showing buffer @from for @to. @from is
  // released as soon as the composites that sampled it are done: now when
  // none did, on the last reported fence when that covers them, and on the
  // next one otherwise. @fenced: this backend reports a release fence per
  // composite even if none has arrived yet (the Vulkan ones). Caller holds
  // `mutex`.
  void ShmSwitchedLocked(const uint32_t from,
                         const uint32_t to,
                         const bool fenced) const {
    if (!shm_granted || from == to) {
      return;
    }
    // @to is shown again, so a release still owed for it is not.
    shm_superseded.erase(
        std::remove(shm_superseded.begin(), shm_superseded.end(), to),
        shm_superseded.end());
    const auto it = shm_last_sampled.find(from);
    const uint64_t sampled = it != shm_last_sampled.end() ? it->second : 0;
    if (sampled == 0 || (!fenced && !release_fences_seen)) {
      SignalRelease(from);
    } else if (sampled <= shm_fenced_clock) {
      RelayReleaseLocked(from, release_fence_fd);
    } else if (std::find(shm_superseded.begin(), shm_superseded.end(), from) ==
               shm_superseded.end()) {
      shm_superseded.push_back(from);
    }
  }

  // Signal @id's release eventfd once @fence does (now for -1). Borrows
  // @fence. Caller holds `mutex`.
  void RelayReleaseLocked(const uint32_t id, const int fence) const {
    const auto it = release_efds.find(id);
    if (it == release_efds.end()) {
      return;
    }
    const int efd = it->second;
    release_efds.erase(it);
    FenceRelay::Get().Add(fence >= 0 ? ::dup(fence) : -1, efd);
  }

  // Release every superseded SOFTWARE_SHM buffer once @fence (a composite's
  // release fence, or -1 for none) signals. Borrows @fence. Caller holds
  // `mutex`.
  void ReleaseShmSupersededLocked(const int fence) const {
    for (const uint32_t id : shm_superseded) {
      RelayReleaseLocked(id, fence);
    }
    shm_superseded.clear();
  }

  // Create this frame's release eventfd, hand the producer a dup as its release
  // fence (via *out_fd), and keep our copy keyed on buffer_id to signal later.
  // A stale entry for the same slot is retired first. Caller holds `mutex`.
  void HandBackReleaseEventfd(uint32_t buffer_id, int* out_fd) {
    SignalRelease(buffer_id);  // retire any stale eventfd for this slot
    const int ef = eventfd(0, EFD_CLOEXEC);
    if (ef < 0) {
      ihs::log::warn(
          "[ihs_pv] eventfd() failed (errno={}); producer throttles "
          "conservatively this frame",
          errno);
      return;  // *out_fd stays -1
    }
    if (out_fd != nullptr) {
      const int dup_fd = ::dup(ef);
      if (dup_fd < 0) {
        ihs::log::warn("[ihs_pv] dup(release eventfd) failed (errno={})",
                       errno);
        close(ef);  // don't leak ef or leave a stale release_efds entry the
        return;     // producer never got a fence to wait on
      }
      // The caller may already have stored a dup of the compositor's release
      // fence here (HandBackReleaseFence runs first on the EGL path), which
      // happens only on an explicit-sync submit and only once a backend
      // publishes one. That fence wins: it is a sync_file the producer can
      // wait on in the GPU, where this eventfd forces a CPU round trip per
      // frame (#720). The eventfd is still created and stored below -- it is
      // what SignalRelease fires, and it is what an implicit-sync submit or a
      // display with no exportable fence gets handed instead.
      //
      // Whichever one loses is closed here. Overwriting without closing leaked
      // one sync_file per explicit-sync submit, which grew the fd table
      // through each power of two (a ~100 ms RCU stall on a Pi 4 at 256 and
      // 512) and reached the 1024 soft limit about half a minute into a 30fps
      // stream.
      const bool kept_fence = *out_fd >= 0;
      if (kept_fence) {
        close(dup_fd);  // the producer keeps the sync_file it already has
      } else {
        *out_fd = dup_fd;
      }
      // Logged on change, not per frame: which of the two a producer is
      // actually getting is the difference between a GPU wait and a CPU one,
      // and nothing else in a log distinguishes them.
      if (kept_fence != released_with_fence) {
        released_with_fence = kept_fence;
        ihs::log::debug("[ihs_pv] release fence for this view is now a {}",
                        kept_fence ? "sync_file" : "eventfd");
      }
    }
    release_efds[buffer_id] = ef;
  }

 private:
  int32_t id_;
  bool disposed_{false};
};

#if IVI_HAVE_VULKAN
// One importer per process (a single Vulkan device), initialized once from the
// backend's Vulkan context at host install. Stays not-ready when the active
// backend is not Vulkan or lacks the dma-buf import extensions, in which case
// ihs_pv views fall back to producing no frame.
DmabufVulkanImporter g_importer;
#endif

// A grant's buffers are never submitted again once it ends: each resize
// allocates new ones. Keep the importer from pooling their imports, which
// would hold every revoked buffer with nothing left to reuse it.
void ForgetShmImports(const ShmSlots* slots) {
#if IVI_HAVE_VULKAN
  if (slots == nullptr) {
    return;
  }
  for (uint32_t i = 0; i < ShmSlots::kCount; ++i) {
    g_importer.Forget(slots->dev(i), slots->ino(i));
  }
#else
  (void)slots;
#endif
}

#if IVI_HAVE_EGL
// EGL/GL counterpart of g_importer, initialized from the backend's EGL context
// at host install when the active backend is EGL (and Vulkan is absent). Stays
// not-ready on a Vulkan backend.
EglDmabufImporter g_egl_importer;

#endif

// One sync_file per frame per sampled view, exported from the GL command
// stream the compositor just queued. This is the EGL answer to the Vulkan
// backend's PublishReleaseFences and the DRM path's OUT_FENCE: those paths
// have a semaphore or a KMS fence to export, a GL composite has neither, so
// the fence has to be made from the command stream itself.
//
// Published through the same field the other backends set, so the submit path
// hands it back unchanged. When the display cannot export one the field is
// left alone and the producer stays on the per-slot eventfd.
//
// Defined outside the EGL guard, body inside it: the override exists in the
// vtable in every configuration, so a build with no EGL backend needs this
// symbol too, and there it is simply a no-op.
void IhsPluginView::PublishGlReleaseFence() {
#if IVI_HAVE_EGL
  const int fd = g_egl_importer.CreateReleaseFenceFd();
  if (fd >= 0) {
    SetReleaseFenceFd(fd);  // takes ownership
  }
#endif
}

// Margin, in submits, before a retired import is destroyed: safely more than
// the frames the compositor keeps in flight, so no present command buffer still
// binds it by the time it is freed.
constexpr uint64_t kImportRetireMargin = 8;

IhsPluginView::~IhsPluginView() {
  Teardown();
  ForgetShmImports(shm.get());
  // The backend has let go of the view, so it holds none of its frames: fire
  // every release it never handed back. A producer that keeps its buffers past
  // the view waits on these.
  const std::lock_guard<std::mutex> lock(mutex);
  while (!release_efds.empty()) {
    SignalRelease(release_efds.begin()->first);
  }
}

void IhsPluginView::Teardown() {
  // Stop any producer thread that still holds this view BEFORE freeing the
  // imports it submits into — run outside the lock, since the dispose join may
  // let that thread take the lock (GetVulkanImage/submit) on its way out.
  DisposePlugin();
  const std::lock_guard<std::mutex> lock(mutex);
  if (release_fence_fd >= 0) {
    close(release_fence_fd);
    release_fence_fd = -1;
  }
  if (pending_acquire_fd >= 0) {
    close(pending_acquire_fd);
    pending_acquire_fd = -1;
  }
  // Extra layers first: dropping one signals its slot through release_efds.
  ClearExtraLayersLocked();
  // The release eventfds stay. A frame the compositor still holds is handed
  // back through this view when the compositor lets go of it, and the
  // destructor fires whatever is left.
#if IVI_HAVE_VULKAN
  // With explicit-sync acquire the compositor's read of these imports is gated
  // on the producer's fence, so a re-create can dispose this view while a
  // compositor frame is still recording or in flight binding them (a GPU
  // completion fence can't cover a not-yet-submitted record). Hand the frees to
  // the backend, which runs them at the top of a later present — after prior
  // frames' fences and before recording — so no frame binds a freed image.
  const auto defer = [this](DmabufVulkanImporter::ImportedImage img) {
    if (backend_ != nullptr) {
      backend_->ScheduleDeferredDestroy(
          [img]() mutable { g_importer.Destroy(&img); });
    } else {
      g_importer.Destroy(&img);
    }
  };
  for (auto& [buffer_id, image] : buffers) {
    defer(image);
  }
  buffers.clear();
  for (auto& r : retired) {
    defer(r.image);
  }
  retired.clear();
  // The scanout dups are plain fds, so they close here rather than going
  // through the deferred free the VkImages need.
  for (auto& [id, sb] : scanout) {
    for (int& fd : sb.fd) {
      if (fd >= 0) {
        ::close(fd);
        fd = -1;
      }
    }
  }
  scanout.clear();
  current_buffer_valid = false;
#endif

#if IVI_HAVE_EGL
  // A frame stashed but never imported (submitted with no present before
  // dispose) still owns its dma-buf fds — close them so they don't leak.
  // (CloseFrameFds is defined below this out-of-line dtor, so close inline.)
  if (pending_egl.valid) {
    for (uint32_t i = 0; i < pending_egl.frame.plane_count && i < 4; ++i) {
      if (pending_egl.frame.plane_fd[i] >= 0) {
        close(pending_egl.frame.plane_fd[i]);
      }
    }
    if (pending_egl.acquire_fence_fd >= 0) {
      close(pending_egl.acquire_fence_fd);
      pending_egl.acquire_fence_fd = -1;
    }
    pending_egl.valid = false;
  }
  // Same deferred free for the GL imports (glDeleteTextures needs the GL
  // context current, which the backend's deferred-destroy runs at a present).
  const auto defer_egl = [this](EglDmabufImporter::ImportedTexture tex) {
    if (backend_ != nullptr) {
      backend_->ScheduleDeferredDestroy(
          [tex]() mutable { g_egl_importer.Destroy(&tex); });
    } else {
      g_egl_importer.Destroy(&tex);
    }
  };
  for (auto& [buffer_id, tex] : buffers_egl) {
    defer_egl(tex);
  }
  buffers_egl.clear();
  for (auto& r : retired_egl) {
    defer_egl(r.texture);
  }
  retired_egl.clear();
#endif
}

// Close every plane fd a frame still owns (its import did not consume them).
void CloseFrameFds(const IhsFrame* frame) {
  if (frame == nullptr) {
    return;  // an image layer: no fds
  }
  // One fd may back several planes (IhsFrame contract), so a plane_fd can
  // repeat across entries. Close each distinct numeric fd once -- closing a
  // duplicate a second time could close an unrelated fd that reused the number.
  for (uint32_t i = 0; i < frame->plane_count && i < 4; ++i) {
    if (frame->plane_fd[i] < 0) {
      continue;
    }
    bool already_closed = false;
    for (uint32_t j = 0; j < i; ++j) {
      if (frame->plane_fd[j] == frame->plane_fd[i]) {
        already_closed = true;
        break;
      }
    }
    if (!already_closed) {
      close(frame->plane_fd[i]);
    }
  }
}

#if IVI_HAVE_VULKAN
// Close the dups retained for direct scanout. Safe while a plane is still
// scanning the buffer: the KMS framebuffer holds its own reference, and the
// scene's pool dups whatever it keeps.
void CloseScanoutBuffer(IhsPluginView::ScanoutBuffer* sb) {
  if (sb == nullptr) {
    return;
  }
  for (int& fd : sb->fd) {
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
  }
  sb->plane_count = 0;
}

// Dup @p frame's plane fds for direct scanout, before an import consumes
// them. False, with nothing left open, when a plane has no fd or a dup fails;
// the frame is then composited rather than placed, which is not fatal.
bool DupForScanout(const IhsFrame& frame, IhsPluginView::ScanoutBuffer* sb) {
  *sb = {};
  sb->plane_count = frame.plane_count < 4 ? frame.plane_count : 4;
  sb->width = frame.width;
  sb->height = frame.height;
  sb->fourcc = frame.format.fourcc;
  sb->modifier = frame.format.modifier;
  sb->bottom_up = (frame.flags & IHS_PV_FRAME_BOTTOM_UP) != 0;
  bool ok = sb->plane_count > 0;
  for (uint32_t pi = 0; pi < sb->plane_count; ++pi) {
    sb->offset[pi] = frame.plane_offset[pi];
    sb->stride[pi] = frame.plane_stride[pi];
    sb->fd[pi] = frame.plane_fd[pi] >= 0 ? ::dup(frame.plane_fd[pi]) : -1;
    if (sb->fd[pi] < 0) {
      ok = false;
    }
  }
  if (!ok) {
    CloseScanoutBuffer(sb);
  }
  return ok;
}

// True while `id` is the frame the compositor samples. Caller holds v->mutex.
bool OnScreenVulkanLocked(const IhsPluginView* v, const uint32_t id) {
  if (v->current != nullptr && v->current_buffer_id == id) {
    return true;
  }
  return std::any_of(v->extra_layers.begin(), v->extra_layers.end(),
                     [id](const auto& entry) {
                       return entry.second.current != nullptr &&
                              entry.second.current_buffer_id == id;
                     });
}

// Drop the Vulkan import cached for `id` (destroyed on a later submit once the
// reap margin has passed) and the scanout dups beside it. Caller holds
// v->mutex.
void RetireVulkanImportLocked(IhsPluginView* v, const uint32_t id) {
  if (const auto it = v->buffers.find(id); it != v->buffers.end()) {
    if (v->current == &it->second) {
      v->current = nullptr;
      v->current_buffer_valid = false;
    }
    // An extra layer showing the same buffer loses it too, rather than keep a
    // pointer into an erased node.
    for (auto& [layer_id, x] : v->extra_layers) {
      if (x.current == &it->second) {
        x.current = nullptr;
      }
    }
    v->retired.push_back({it->second, v->submit_seq + kImportRetireMargin});
    v->buffers.erase(it);
  }
  if (const auto sit = v->scanout.find(id); sit != v->scanout.end()) {
    CloseScanoutBuffer(&sit->second);
    v->scanout.erase(sit);
  }
}
#endif

#if IVI_HAVE_EGL
void IhsPluginView::DropEglImportLocked(const uint32_t id) const {
  if (const auto it = buffers_egl.find(id); it != buffers_egl.end()) {
    if (current_egl == &it->second) {
      current_egl = nullptr;
    }
    for (auto& [layer_id, x] : extra_layers) {
      if (x.current_egl == &it->second) {
        x.current_egl = nullptr;
      }
    }
    retired_egl.push_back({it->second, submit_seq + kImportRetireMargin});
    buffers_egl.erase(it);
  }
}

void IhsPluginView::RetireEglImportLocked(const uint32_t id) const {
  DropEglImportLocked(id);
  SignalRelease(id);
}
#endif

void IhsPluginView::ClearExtraLayersLocked() {
  for (auto& [layer_id, x] : extra_layers) {
#if IVI_HAVE_VULKAN
    if (x.acquire_fd >= 0) {
      close(x.acquire_fd);
    }
#endif
#if IVI_HAVE_EGL
    if (x.pending.valid) {
      // Never drawn: unless a plane has it, nothing else will release its
      // slot.
      if (OwnsSupersededReleaseLocked(x.offer, x.pending)) {
        SignalRelease(x.pending.frame.buffer_id);
      }
      CloseFrameFds(&x.pending.frame);
      if (x.pending.acquire_fence_fd >= 0) {
        close(x.pending.acquire_fence_fd);
      }
    }
#endif
    (void)x;
  }
  extra_layers.clear();
  extra_order.clear();
}

#if IVI_HAVE_EGL
// Raster-thread lazy import for the EGL path: HostSubmit stashed the frame
// (plugin thread, no GL context); import it here, where the EGL compositor
// calls us with the context current, caching per ring buffer like the Vulkan
// path.
template <typename Resolve>
void IhsPluginView::ImportPendingEglLocked(std::unique_lock<std::mutex>& lock,
                                           const Resolve& resolve) const {
  EglSlot slot;
  if (!resolve(&slot) || !slot.pending->valid) {
    return;
  }
  // The GL-texture fallback samples the buffer directly with no plane
  // IN_FENCE_FD, so block until the producer's writes complete before
  // sampling, then release the fence. Only reached when direct scanout is
  // unavailable (the fence otherwise rides the plane's IN_FENCE_FD via
  // GetDmabuf), so this wait is off the hot path. Drop the lock across the
  // (bounded) wait so a wedged fence can't block HostSubmit or dispose; take
  // ownership of the fd first so a superseding submit won't close it, and
  // loop so a frame that arrived while unlocked is also waited on — we never
  // sample ahead of the producer. On timeout/error we sample best-effort but
  // warn.
  while (slot.pending->valid && slot.pending->acquire_fence_fd >= 0) {
    const int fence = slot.pending->acquire_fence_fd;
    slot.pending->acquire_fence_fd = -1;
    // Explicit sync (#513): hand the fence to the GL driver and let the GPU
    // wait on it. Cheap and non-blocking, so it runs under the lock — unlike
    // the CPU wait below, there is nothing to drop the lock across. On
    // success EGL owns the fd, so we must not close it here.
    if (g_egl_importer.WaitAcquireFence(fence)) {
      continue;
    }
    // No native fence sync on this display (or the sync failed): fall back to
    // the CPU wait, which still owns the fd.
    lock.unlock();
    pollfd pfd{fence, POLLIN, 0};
    int pr = 0;
    while ((pr = ::poll(&pfd, 1, 1000)) < 0 && errno == EINTR) {
    }
    // Only POLLIN means the fence signaled; poll() can also wake on
    // POLLERR/POLLHUP/POLLNVAL (>0 with no POLLIN), which is a failure, not a
    // signal. Sample best-effort either way, but warn.
    if (pr <= 0 || (pfd.revents & POLLIN) == 0) {
      ihs::log::warn(
          "[ihs_pv] GL-fallback acquire-fence wait {} (fd={}, "
          "revents=0x{:x});"
          " sampling anyway — frame may tear",
          pr == 0 ? "timed out" : "failed", fence, pfd.revents);
    }
    close(fence);
    lock.lock();
    // The view may have been disposed, or this layer replaced or removed,
    // while the lock was dropped for the wait.
    if (!resolve(&slot)) {
      return;
    }
  }
  if (!slot.pending->valid) {
    return;
  }
  // The compositor samples the texture synchronously after this, so GL's own
  // deferred deletion already covers in-flight draws; the reap margin is
  // safety.
  for (auto rit = retired_egl.begin(); rit != retired_egl.end();) {
    if (submit_seq >= rit->reap_at) {
      g_egl_importer.Destroy(&rit->texture);  // GL context current here
      rit = retired_egl.erase(rit);
    } else {
      ++rit;
    }
  }
  IhsFrame& f = slot.pending->frame;
  // What was shown until now, for a SOFTWARE_SHM view's release.
  const bool showed = *slot.current != nullptr;
  const uint32_t shown_id = *slot.current_id;
  if (slot.pending->reimport) {
    // Not RetireEglImportLocked: the id's release eventfd is this new frame's.
    DropEglImportLocked(f.buffer_id);
    slot.pending->reimport = false;
  }
  const auto it = buffers_egl.find(f.buffer_id);
  if (it != buffers_egl.end() && it->second.width == f.width &&
      it->second.height == f.height) {
    CloseFrameFds(&f);  // redundant handle to the cached import
    *slot.current = &it->second;
    *slot.current_id = f.buffer_id;
    *slot.current_bottom_up = (f.flags & IHS_PV_FRAME_BOTTOM_UP) != 0;
    *slot.current_frame = slot.pending->stash_seq;
  } else {
    if (it != buffers_egl.end()) {
      // A resize: the old import goes, and every layer still pointing at it
      // is cleared. Its release eventfd is this new frame's, so no release.
      DropEglImportLocked(f.buffer_id);
    }
    EglDmabufImporter::ImportedTexture imported;
    const bool ok =
        slot.pending->image != nullptr
            ? g_egl_importer.Adopt(slot.pending->image, f.width, f.height,
                                   slot.pending->image_external, &imported)
            : g_egl_importer.Import(f, &imported);
    if (ok) {
      auto pos = buffers_egl.emplace(f.buffer_id, imported).first;
      *slot.current = &pos->second;
      *slot.current_id = f.buffer_id;
      *slot.current_bottom_up = (f.flags & IHS_PV_FRAME_BOTTOM_UP) != 0;
      *slot.current_frame = slot.pending->stash_seq;
      // Synthesised ids never repeat, so every earlier entry is dead. Retire
      // them (the reap margin covers a compositor present still binding one)
      // so the cache holds just the current import rather than growing per
      // frame. Only a plain ihs_pv_submit producer synthesises ids, and such
      // a submit clears the extra layers, so no other layer holds one.
      if (synth_buffer_id.load(std::memory_order_relaxed)) {
        for (auto bit = buffers_egl.begin(); bit != buffers_egl.end();) {
          if (bit->first != f.buffer_id) {
            retired_egl.push_back(
                {bit->second, submit_seq + kImportRetireMargin});
            bit = buffers_egl.erase(bit);
          } else {
            ++bit;
          }
        }
      }
    } else {
      CloseFrameFds(&f);  // import left the fds untouched on failure
      // Nothing will sample a frame that was not imported, so nothing else
      // releases it: without this the producer waits on the buffer for good.
      SignalRelease(f.buffer_id);
    }
  }
  *slot.geom = slot.pending->geom;
  slot.pending->valid = false;
  if (showed && *slot.current != nullptr) {
    ShmSwitchedLocked(shown_id, *slot.current_id, /*fenced=*/false);
  }
  // A retired frame that was on screen may be off it now.
  for (const uint32_t id : deferred_retire.ReleaseOffScreen(
           [this](uint32_t id) { return OnScreenEglLocked(id); })) {
    RetireEglImportLocked(id);
  }
}

uint32_t IhsPluginView::GetGlTextureName() const {
  std::unique_lock<std::mutex> lock(mutex);
  if (gl_held && current_egl != nullptr) {
    ShmSampledLocked(current_egl_buffer_id);
    return current_egl->texture;
  }
  // Importing a newer frame for layer 0 means any open offer of an older one
  // was abandoned.
  if (pending_egl.valid) {
    AbandonStaleOfferLocked(offer0, pending_egl.frame.buffer_id);
  }
  ImportPendingEglLocked(lock, [this](EglSlot* s) {
    s->pending = &pending_egl;
    s->current = &current_egl;
    s->current_id = &current_egl_buffer_id;
    s->current_bottom_up = &current_egl_bottom_up;
    s->current_frame = &current_egl_frame;
    s->geom = &geom0;
    return true;
  });
  if (current_egl != nullptr) {
    ShmSampledLocked(current_egl_buffer_id);
  }
  return current_egl != nullptr ? current_egl->texture : 0;
}

ICompositorSurface::GlLayerTexture IhsPluginView::GetLayerGlTexture(
    const size_t index) const {
  GlLayerTexture out;
  if (index == 0) {
    // Layer 0 is the single-frame path; GetGlTextureName imports its frame.
    out.name = GetGlTextureName();
    const std::lock_guard<std::mutex> lock(mutex);
    if (layer0_hidden || out.name == 0 || current_egl == nullptr) {
      return {};
    }
    out.width = static_cast<int32_t>(current_egl->width);
    out.height = static_cast<int32_t>(current_egl->height);
    out.external = current_egl->external;
    out.top_first = !current_egl_bottom_up;
    out.buffer_id = current_egl_buffer_id;
    out.geometry = geom0;
    out.frame = current_egl_frame;
    return out;
  }
  std::unique_lock<std::mutex> lock(mutex);
  if (index > extra_order.size()) {
    return out;
  }
  const uint32_t layer_id = extra_order[index - 1];
  const auto held = extra_layers.find(layer_id);
  const bool take_new = !gl_held || held == extra_layers.end() ||
                        held->second.current_egl == nullptr;
  if (take_new && held != extra_layers.end() && held->second.pending.valid) {
    AbandonStaleOfferLocked(held->second.offer,
                            held->second.pending.frame.buffer_id);
  }
  ImportPendingEglLocked(lock, [this, layer_id, take_new](EglSlot* s) {
    if (!take_new) {
      return false;
    }
    const auto it = extra_layers.find(layer_id);
    if (it == extra_layers.end()) {
      return false;
    }
    s->pending = &it->second.pending;
    s->current = &it->second.current_egl;
    s->current_id = &it->second.current_egl_buffer_id;
    s->current_bottom_up = &it->second.current_egl_bottom_up;
    s->current_frame = &it->second.current_egl_frame;
    s->geom = &it->second.geom;
    return true;
  });
  const auto it = extra_layers.find(layer_id);
  if (it == extra_layers.end() || it->second.current_egl == nullptr) {
    return out;
  }
  const ExtraLayer& x = it->second;
  out.name = x.current_egl->texture;
  out.width = static_cast<int32_t>(x.current_egl->width);
  out.height = static_cast<int32_t>(x.current_egl->height);
  out.external = x.current_egl->external;
  out.top_first = !x.current_egl_bottom_up;
  out.buffer_id = x.current_egl_buffer_id;
  out.geometry = x.geom;
  out.frame = x.current_egl_frame;
  return out;
}
#endif

// platform_view_listener trampolines: the registry drives these with the
// listener context (the IhsPluginView*), which we forward into the plugin's
// IhsPvCallbacks.
//
// accept_gesture/reject_gesture are wired for completeness rather than because
// anything calls them. Flutter emits acceptGesture/rejectGesture only from
// DarwinPlatformViewController; the PlatformViewLink/PlatformViewSurface path
// an ihs_pv view is built from settles the gesture arena inside the render
// object, flushing or dropping the cached pointer events without a platform
// message. So a plugin's callbacks stay unreached on Linux until something
// drives that channel — the host side is simply no longer the reason why.
void DropShmGrant(IhsPluginView* v);

void ListenerResize(double width, double height, void* data) {
  auto* view = static_cast<IhsPluginView*>(data);
  const uint32_t w = IhsPluginView::Pixels(width);
  const uint32_t h = IhsPluginView::Pixels(height);
  // A SOFTWARE_SHM grant's buffers have the view's size, so a new size ends
  // the grant, and the producer negotiates again for buffers that fit (#721).
  const bool revoke = view->granted_kind == IHS_PV_KIND_SOFTWARE_SHM &&
                      (w != view->shm_width || h != view->shm_height);
  view->shm_width = w;
  view->shm_height = h;
  if (revoke) {
    DropShmGrant(view);
    view->granted_kind = IHS_PV_KIND_NONE;
  }
  if (view->callbacks.resize != nullptr) {
    view->callbacks.resize(view->plugin_user_data, width, height);
  }
  if (revoke && view->callbacks.renegotiate != nullptr) {
    view->callbacks.renegotiate(view->plugin_user_data);
  }
}

void ListenerOnTouch(int32_t action,
                     int32_t point_count,
                     size_t pointer_data_size,
                     const double* pointer_data,
                     void* data) {
  auto* view = static_cast<IhsPluginView*>(data);
  if (view->callbacks.on_touch != nullptr) {
    view->callbacks.on_touch(view->plugin_user_data, action, point_count,
                             pointer_data_size, pointer_data);
  }
}

void ListenerAcceptGesture(int32_t /* id */, void* data) {
  auto* view = static_cast<IhsPluginView*>(data);
  if (view->callbacks.accept_gesture != nullptr) {
    view->callbacks.accept_gesture(view->plugin_user_data);
  }
}

void ListenerRejectGesture(int32_t /* id */, void* data) {
  auto* view = static_cast<IhsPluginView*>(data);
  if (view->callbacks.reject_gesture != nullptr) {
    view->callbacks.reject_gesture(view->plugin_user_data);
  }
}

void ListenerSetSuspended(int32_t /* id */, uint8_t suspended, void* data) {
  auto* view = static_cast<IhsPluginView*>(data);
  if (view->callbacks.set_suspended != nullptr) {
    view->callbacks.set_suspended(view->plugin_user_data, suspended);
  }
}

void ListenerRenegotiate(int32_t /* id */, void* data) {
  auto* view = static_cast<IhsPluginView*>(data);
  if (view->callbacks.renegotiate != nullptr) {
    view->callbacks.renegotiate(view->plugin_user_data);
  }
}

void ListenerDispose(bool /*hybrid*/, void* data) {
  static_cast<IhsPluginView*>(data)->DisposePlugin();
}

const platform_view_listener kListener = {
    /* resize */ ListenerResize,
    /* set_direction */ nullptr,
    /* set_offset */ nullptr,
    /* on_touch */ ListenerOnTouch,
    /* dispose */ ListenerDispose,
    /* accept_gesture */ ListenerAcceptGesture,
    /* reject_gesture */ ListenerRejectGesture,
    /* set_suspended */ ListenerSetSuspended,
    /* renegotiate */ ListenerRenegotiate,
};

// The registry's instance for a plugin view. Dispose tears the view down here,
// on the platform thread; its memory lasts until the backend drops it too.
class IhsPluginViewOwner final : public PlatformView {
 public:
  IhsPluginViewOwner(const PlatformViewRegistry::CreateRequest& request,
                     std::shared_ptr<IhsPluginView> view)
      : PlatformView(request.id,
                     request.view_type,
                     request.direction,
                     request.left,
                     request.top,
                     request.width,
                     request.height),
        view_(std::move(view)) {}
  ~IhsPluginViewOwner() override {
    if (view_ != nullptr) {
      view_->Teardown();
    }
  }

  IhsPluginViewOwner(const IhsPluginViewOwner&) = delete;
  IhsPluginViewOwner& operator=(const IhsPluginViewOwner&) = delete;

 private:
  std::shared_ptr<IhsPluginView> view_;
};

// --- IhsPvHost implementation -----------------------------------------------

int HostRegisterFactory(void* user_data,
                        const char* view_type,
                        IhsPvFactory factory,
                        void* factory_user_data) {
  auto* state = static_cast<FlutterDesktopEngineState*>(user_data);
  if (state == nullptr || state->platform_view_registry == nullptr) {
    return IHS_PV_ERR_NO_REGISTRY;
  }
  const std::string type(view_type);
  state->platform_view_registry->RegisterFactory(
      type,
      [factory, factory_user_data, state](
          PlatformViewRegistry& registry,
          const PlatformViewRegistry::CreateRequest& request)
          -> std::unique_ptr<PlatformView> {
        auto view = std::make_shared<IhsPluginView>(request);
        view->backend_ = BackendOf(state);

        IhsPvCreateInfo info{};
        info.struct_size = sizeof(info);
        info.id = request.id;
        info.view_type = request.view_type.c_str();
        info.direction = request.direction;
        info.left = request.left;
        info.top = request.top;
        info.width = request.width;
        info.height = request.height;
        if (request.params != nullptr && !request.params->empty()) {
          info.params = request.params->data();
          info.params_size = request.params->size();
        }
        info.view_id = PlatformViewRegistry::ViewHint(
            request, state->engine != nullptr
                         ? std::optional(state->engine->AddedViewCount())
                         : std::nullopt);

        ihs::log::debug("[ihs_pv] create '{}' id {}: view {}",
                        request.view_type, request.id,
                        info.view_id == IHS_PV_VIEW_UNKNOWN
                            ? std::string("unknown")
                            : std::to_string(info.view_id));
        const int rc = factory(&info, factory_user_data,
                               reinterpret_cast<IhsPlatformView*>(view.get()),
                               &view->callbacks, &view->plugin_user_data);
        if (rc != IHS_PV_OK) {
          ihs::log::warn("[ihs_pv] factory for '{}' refused (rc={})",
                         request.view_type, rc);
          return nullptr;
        }
        view->presentation_sink->Open(view->callbacks, view->plugin_user_data);

        // Drive lifecycle through the registry's listener table, and register
        // the compositor surface so the backend pulls frames. The backend
        // shares ownership: a release it queued against an earlier frame can
        // run after dispose, and must find the view, emptied, not its memory
        // reused by the next one.
        registry.RegisterListener(request.id, &kListener, view.get());
        if (state->view_controller != nullptr &&
            state->view_controller->view != nullptr) {
          state->view_controller->view->RegisterCompositorSurface(request.id,
                                                                  view);
        }
        return std::make_unique<IhsPluginViewOwner>(request, std::move(view));
      });
  return IHS_PV_OK;
}

void HostUnregisterFactory(void* user_data, const char* view_type) {
  auto* state = static_cast<FlutterDesktopEngineState*>(user_data);
  if (state != nullptr && state->platform_view_registry != nullptr) {
    state->platform_view_registry->UnregisterFactory(std::string(view_type));
  }
}

// The packed-RGB fourccs every import path here accepts unconditionally: the
// Vulkan importer maps all four to a VkFormat, and the EGL importer takes them
// on a plain GL_TEXTURE_2D (its format switch only separates YUV, which needs
// GL_TEXTURE_EXTERNAL_OES).
//
// This list exists so a plugin that passes no formats -- documented as "any the
// backend offers" -- gets told which one it got. Without it caps.format_count
// is 0, choose_format falls through to a zeroed IhsFormatModifier, and the
// grant reports fourcc 0: a plugin then either guesses or allocates against
// zero, which gbm accepts and eglCreateImageKHR later rejects with
// EGL_BAD_MATCH, surfacing as a driver fault far from the cause.
//
// LINEAR per the IhsFormatModifier contract ("DRM_FORMAT_MOD_LINEAR when
// unsure"): it is what every importer can read, and scanout modifier
// negotiation is a separate step the grant already carries. YUV producers are
// unaffected -- they name their format explicitly rather than asking for any.
constexpr uint32_t HostFourcc(const char a,
                              const char b,
                              const char c,
                              const char d) {
  return static_cast<uint32_t>(a) | (static_cast<uint32_t>(b) << 8) |
         (static_cast<uint32_t>(c) << 16) | (static_cast<uint32_t>(d) << 24);
}

constexpr IhsFormatModifier kDmabufImportFormats[] = {
    {HostFourcc('X', 'R', '2', '4'), 0, 0},  // DRM_FORMAT_XRGB8888, LINEAR
    {HostFourcc('A', 'R', '2', '4'), 0, 0},  // DRM_FORMAT_ARGB8888, LINEAR
    {HostFourcc('X', 'B', '2', '4'), 0, 0},  // DRM_FORMAT_XBGR8888, LINEAR
    {HostFourcc('A', 'B', '2', '4'), 0, 0},  // DRM_FORMAT_ABGR8888, LINEAR
};

// YUV, offered only with the modifiers the importer confirms, never assumed:
// no importer is known to take all of these, and a hardware decoder's output
// is rarely LINEAR (SAND128 on a Raspberry Pi). A plugin names its YUV format
// explicitly, but a producer that picks from the offer -- a Wayland server
// passing it on to its clients as linux-dmabuf formats -- can only use what
// is listed here. The EGL importer binds all of them as external textures;
// the Vulkan one, NV12.
constexpr uint32_t kDmabufProbedYuvFourccs[] = {
    HostFourcc('N', 'V', '1', '2'),  // DRM_FORMAT_NV12
    HostFourcc('N', 'V', '2', '1'),  // DRM_FORMAT_NV21
    HostFourcc('N', 'V', '1', '6'),  // DRM_FORMAT_NV16
    HostFourcc('N', 'V', '6', '1'),  // DRM_FORMAT_NV61
    HostFourcc('Y', 'U', '1', '2'),  // DRM_FORMAT_YUV420
    HostFourcc('Y', 'V', '1', '2'),  // DRM_FORMAT_YVU420
    HostFourcc('Y', 'U', '1', '6'),  // DRM_FORMAT_YUV422
    HostFourcc('Y', 'U', '2', '4'),  // DRM_FORMAT_YUV444
    HostFourcc('P', '0', '1', '0'),  // DRM_FORMAT_P010
    HostFourcc('Y', 'U', 'Y', 'V'),  // DRM_FORMAT_YUYV
    HostFourcc('U', 'Y', 'V', 'Y'),  // DRM_FORMAT_UYVY
};

// The formats the dma-buf kinds offer when the active importer can say which
// modifiers it will take: those first, best first, then the YUV ones it
// confirms, then the assumed list behind them.
//
// Preference, not a filter. A producer that can honor the order lands on a
// modifier the driver admits; one that can only make LINEAR -- anything
// filling pixels on the CPU -- still finds it further down the list and keeps
// working. Dropping the assumed entries would impose tiling on every such
// producer to satisfy a rule nothing currently enforces. A duplicate is
// harmless: it is the same offer twice, and the first wins.
//
// Empty when the probe found nothing, which leaves the assumed list to stand
// on its own.
template <typename Probe>
std::vector<IhsFormatModifier> ProbedOffer(const char* importer,
                                           const Probe& probe) {
  std::vector<IhsFormatModifier> offered;
  for (const IhsFormatModifier& f : kDmabufImportFormats) {
    for (const uint64_t m : probe(f.fourcc)) {
      offered.push_back({f.fourcc, 0, m});
    }
  }
  const size_t rgb = offered.size();
  for (const uint32_t fourcc : kDmabufProbedYuvFourccs) {
    for (const uint64_t m : probe(fourcc)) {
      offered.push_back({fourcc, 0, m});
    }
  }
  if (offered.empty()) {
    return offered;
  }
  const size_t yuv = offered.size() - rgb;
  for (const IhsFormatModifier& f : kDmabufImportFormats) {
    offered.push_back(f);
  }
  ihs::log::debug(
      "[ihs_pv] dma-buf formats ({}): {} device-probed, {} of them YUV, {} "
      "assumed",
      importer, rgb + yuv, yuv, std::size(kDmabufImportFormats));
  return offered;
}

// The dev_t of the render node at @p path, or 0.
uint64_t RenderNodeDev(const char* path) {
  struct stat st{};
  if (path == nullptr || ::stat(path, &st) != 0 || !S_ISCHR(st.st_mode)) {
    return 0;
  }
  return static_cast<uint64_t>(st.st_rdev);
}

#if IVI_HAVE_EGL
// The render node of the GPU behind @p display: its EGL device's, which Mesa
// reports for the rendering GPU even when the display came from a KMS-only
// device (kmsro -- vc4 display, v3d rendering on a Raspberry Pi).
uint64_t EglRenderDevice(void* display) {
#ifndef EGL_DRM_RENDER_NODE_FILE_EXT
#define EGL_DRM_RENDER_NODE_FILE_EXT 0x3377
#endif
  const auto query_display = reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(
      eglGetProcAddress("eglQueryDisplayAttribEXT"));
  const auto query_device = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(
      eglGetProcAddress("eglQueryDeviceStringEXT"));
  EGLAttrib device = 0;
  if (query_display == nullptr || query_device == nullptr ||
      query_display(display, EGL_DEVICE_EXT, &device) != EGL_TRUE ||
      device == 0) {
    return 0;
  }
  const auto dev = reinterpret_cast<EGLDeviceEXT>(device);
  const char* exts = query_device(dev, EGL_EXTENSIONS);
  if (exts == nullptr ||
      std::strstr(exts, "EGL_EXT_device_drm_render_node") == nullptr) {
    return 0;
  }
  return RenderNodeDev(query_device(dev, EGL_DRM_RENDER_NODE_FILE_EXT));
}
#endif

#if IVI_HAVE_VULKAN
// The render node of @p vk's physical device, from VK_EXT_physical_device_drm.
uint64_t VulkanRenderDevice(const BackendVulkanContext& vk) {
  const auto gipa =
      reinterpret_cast<PFN_vkGetInstanceProcAddr>(vk.get_instance_proc_addr);
  if (gipa == nullptr || vk.physical_device == nullptr) {
    return 0;
  }
  const auto instance = static_cast<VkInstance>(vk.instance);
  const auto physical = static_cast<VkPhysicalDevice>(vk.physical_device);
  const auto enumerate =
      reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
          gipa(instance, "vkEnumerateDeviceExtensionProperties"));
  const auto properties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
      gipa(instance, "vkGetPhysicalDeviceProperties2"));
  if (enumerate == nullptr || properties2 == nullptr) {
    return 0;
  }
  uint32_t count = 0;
  if (enumerate(physical, nullptr, &count, nullptr) != VK_SUCCESS) {
    return 0;
  }
  std::vector<VkExtensionProperties> exts(count);
  if (enumerate(physical, nullptr, &count, exts.data()) != VK_SUCCESS) {
    return 0;
  }
  const bool has_drm =
      std::any_of(exts.begin(), exts.end(), [](const VkExtensionProperties& e) {
        return std::strcmp(e.extensionName, "VK_EXT_physical_device_drm") == 0;
      });
  if (!has_drm) {
    return 0;
  }
  VkPhysicalDeviceDrmPropertiesEXT drm{};
  drm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
  VkPhysicalDeviceProperties2 props{};
  props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  props.pNext = &drm;
  properties2(physical, &props);
  if (drm.hasRender == VK_FALSE) {
    return 0;
  }
  return static_cast<uint64_t>(makedev(static_cast<unsigned>(drm.renderMajor),
                                       static_cast<unsigned>(drm.renderMinor)));
}
#endif

bool SamplesImageLayers();
bool SamplesVkImageLayers();

// The backend's own GBM device, when it has one (drm-kms-egl, and wayland-egl
// when it opened an allocator), or null.
void* BackendGbmDevice(void* user_data) {
#if IVI_HAVE_EGL
  if (Backend* backend = BackendOf(user_data); backend != nullptr) {
    BackendEglContext egl{};
    if (backend->GetEglContext(&egl)) {
      return egl.gbm_device;
    }
  }
#else
  (void)user_data;
#endif
  return nullptr;
}

// Where SOFTWARE_SHM buffers are allocated: GBM on @p render_device, else on
// the backend's GBM device (*gbm), else on the first render node there is --
// the guess wayland-egl makes for its own allocator, and the only one left to
// a Vulkan backend whose driver cannot name its GPU (no
// VK_EXT_physical_device_drm) on a compositor that sends no main_device.
// Returns the render node to allocate on, 0 with *gbm set to use the
// backend's, or 0 with *gbm null when there is nowhere to allocate.
uint64_t ShmDevice(void* user_data, const uint64_t render_device, void** gbm) {
  *gbm = nullptr;
  if (render_device != 0) {
    return render_device;
  }
  *gbm = BackendGbmDevice(user_data);
  if (*gbm != nullptr) {
    return 0;
  }
  const uint64_t guess = drm_render_node::First();
  if (guess != 0) {
    static std::once_flag warned;
    std::call_once(warned, [guess] {
      ihs::log::warn(
          "[ihs_pv] no render node named for SOFTWARE_SHM; using the first "
          "one, {}:{}",
          major(guess), minor(guess));
    });
  }
  return guess;
}

int HostQueryCapabilities(void* user_data, IhsPvCapabilities* out) {
  out->backend_key = "";
  out->kinds = 0;
  Backend* backend = BackendOf(user_data);
  uint64_t render_device = 0;
  if (backend != nullptr) {
    BackendVulkanContext vk{};
    if (backend->GetVulkanContext(&vk)) {
      out->kinds |= IHS_PV_KIND_TEXTURE_DMABUF_IMPORT;
#if IVI_HAVE_VULKAN
      render_device = VulkanRenderDevice(vk);
#endif
      // vk_image layers (1.21): a producer's image on this device, sampled as
      // it is.
      if (SamplesVkImageLayers()) {
        out->kinds |= IHS_PV_KIND_TEXTURE_VK_IMAGE;
      }
      // Explicit-sync acquire is available when the shared device can import a
      // producer's sync_file as a semaphore — the compositor's platform-view
      // wait path (TakeAcquireFenceFd -> vkImportSemaphoreFdKHR) needs
      // VK_KHR_external_semaphore_fd. Advertise it so a Vulkan producer hands
      // over a fence instead of stalling on the blit.
      for (size_t i = 0; i < vk.device_extension_count; ++i) {
        if (vk.device_extensions[i] != nullptr &&
            std::strcmp(vk.device_extensions[i],
                        "VK_KHR_external_semaphore_fd") == 0) {
          out->explicit_sync = 1;
          break;
        }
      }
    }
#if IVI_HAVE_EGL
    // The EGL backends import a submitted dma-buf into a GL_TEXTURE_2D, so the
    // dma-buf-import kind is offered on a GL context too (a GLES producer
    // path).
    BackendEglContext egl{};
    if (backend->GetEglContext(&egl)) {
      out->kinds |= IHS_PV_KIND_TEXTURE_DMABUF_IMPORT;
      if (render_device == 0 && egl.display != nullptr) {
        render_device = EglRenderDevice(egl.display);
      }
      // Explicit-sync acquire on EGL: the GL-composite path waits on the
      // producer's sync_file with eglWaitSyncKHR before sampling the import
      // (GetGlTextureName), which needs EGL_ANDROID_native_fence_sync on the
      // backend's display. The importer probed that at host install, so ask it
      // rather than re-querying here. Advertise it only when the wait is
      // actually wired: ihs_pv_negotiate refuses EXPLICIT_REQUIRED and caps the
      // granted sync on this flag, so claiming it without honoring it hands the
      // producer a fence nothing waits on (#513).
      if (g_egl_importer.has_native_fence_sync()) {
        out->explicit_sync = 1;
      }
      // Image layers (1.16): the producer's EGLImage bound as it is, for
      // buffers a dma-buf cannot fully describe.
      if (SamplesImageLayers()) {
        out->kinds |= IHS_PV_KIND_TEXTURE_EGL_IMAGE;
      }
      // The DRM-KMS-EGL backend (gbm_device set; wayland-egl leaves it null)
      // runs the plane compositor, which can scan out a submitted dma-buf
      // directly on a KMS overlay plane — offer the zero-copy DRM_PLANE kind.
      // The scene path falls back to GL if a plane can't be allocated for a
      // given frame, so advertising it never hard-fails a view.
      if (egl.gbm_device != nullptr) {
        out->kinds |= IHS_PV_KIND_DRM_PLANE;
      }
    }
#endif
    // Neither context names its GPU's render node (a Vulkan driver without
    // VK_EXT_physical_device_drm, an EGL without the device query): name the
    // render node of the KMS device the shell displays on, if it has one.
    if (render_device == 0 &&
        (out->kinds & IHS_PV_KIND_TEXTURE_DMABUF_IMPORT) != 0U) {
      render_device = drm_render_node::Of(backend->GetKmsDevice());
    }
    // Nor a KMS device (a Wayland client): the device the compositor prefers
    // buffers on, when its dma-buf feedback names one.
    if (render_device == 0 &&
        (out->kinds & IHS_PV_KIND_TEXTURE_DMABUF_IMPORT) != 0U) {
      render_device = drm_render_node::Of(backend->GetCompositorDevice());
    }
  }
  // SOFTWARE_SHM is the floor every producer can fall back to, but its buffers
  // come from GBM. Offer it only when there is a device to allocate them on,
  // so a producer learns that here rather than from a refused grant.
  void* shm_gbm = nullptr;
  if (ShmDevice(user_data, render_device, &shm_gbm) != 0 ||
      shm_gbm != nullptr) {
    out->kinds |= IHS_PV_KIND_SOFTWARE_SHM;
  }
  // Added in 1.14: a caller built against an older header has no room for it.
  if (out->struct_size >=
      offsetof(IhsPvCapabilities, render_device) + sizeof(out->render_device)) {
    out->render_device = render_device;
  }
  // Added in 1.23, under the same rule.
  if (backend != nullptr &&
      out->struct_size >= offsetof(IhsPvCapabilities, latch_lead_ns) +
                              sizeof(out->latch_lead_ns)) {
    out->latch_lead_ns = backend->PlatformViewLatchLeadNs();
  }
  // Added in 1.25, under the same rule.
  if (backend != nullptr &&
      out->struct_size >= offsetof(IhsPvCapabilities, latch_to_display_ns) +
                              sizeof(out->latch_to_display_ns)) {
    out->latch_to_display_ns = backend->PlatformViewLatchToDisplayNs();
  }
  // Name the formats behind the dma-buf kinds. Only when one was actually
  // offered: advertising formats for a capability the backend does not have
  // would hand a plugin a format it can never submit.
  if ((out->kinds & IHS_PV_KIND_TEXTURE_DMABUF_IMPORT) != 0U ||
      (out->kinds & IHS_PV_KIND_DRM_PLANE) != 0U) {
#if IVI_HAVE_VULKAN
    // Offer what the device says it will import before what we assume it will
    // (#597). The hardcoded list is LINEAR for every fourcc, and at least one
    // driver does not advertise LINEAR as sampleable -- it imports the frame
    // and samples it anyway, which is invalid however well it works.
    static std::vector<IhsFormatModifier> offered_vk;
    static std::once_flag probed_vk;
    std::call_once(probed_vk, [] {
      if (g_importer.ready()) {
        offered_vk = ProbedOffer("vulkan", [](uint32_t fourcc) {
          return g_importer.ImportableModifiers(fourcc);
        });
      }
    });
    if (!offered_vk.empty()) {
      out->formats = offered_vk.data();
      out->format_count = offered_vk.size();
      return IHS_PV_OK;
    }
#endif
#if IVI_HAVE_EGL
    // The same for an EGL backend. Without it the offer is LINEAR only, so a
    // producer that could hand the compositor a tiled or compressed buffer
    // (AFBC on Mali, UBWC on Adreno) is steered onto the layout that costs
    // the most bandwidth to sample and to scan out.
    static std::vector<IhsFormatModifier> offered_egl;
    static std::once_flag probed_egl;
    std::call_once(probed_egl, [] {
      if (g_egl_importer.ready()) {
        offered_egl = ProbedOffer("egl", [](uint32_t fourcc) {
          return g_egl_importer.ImportableModifiers(fourcc);
        });
      }
    });
    if (!offered_egl.empty()) {
      out->formats = offered_egl.data();
      out->format_count = offered_egl.size();
      return IHS_PV_OK;
    }
#endif
    out->formats = kDmabufImportFormats;
    out->format_count = std::size(kDmabufImportFormats);
  }
  return IHS_PV_OK;
}

int HostRetireBuffer(void* user_data,
                     IhsPlatformView* view,
                     uint32_t buffer_id);

// End @v's SOFTWARE_SHM grant, if it has one. Its buffers are freed (frames
// already imported keep their own references), and their ids retired, so a
// later grant's buffers under the same ids are imported afresh rather than
// matched to these imports. Releases still owed are paid now: the producer
// does not write these buffers again. Platform thread.
void DropShmGrant(IhsPluginView* v) {
  {
    const std::lock_guard<std::mutex> lock(v->mutex);
    if (!v->shm_granted) {
      return;
    }
    for (const uint32_t id : v->shm_superseded) {
      v->SignalRelease(id);
    }
    v->shm_superseded.clear();
    v->shm_last_sampled.clear();
    ForgetShmImports(v->shm.get());
    v->shm.reset();
    v->shm_granted = false;
  }
  for (uint32_t id = 0; id < ShmSlots::kCount; ++id) {
    HostRetireBuffer(nullptr, reinterpret_cast<IhsPlatformView*>(v), id);
  }
}

int HostGrant(void* user_data,
              IhsPlatformView* view,
              uint32_t kind,
              IhsFormatModifier* format,
              uint32_t* /*out_drm_plane_id*/,
              int* out_shm_fd,
              size_t* out_shm_stride) {
  // A scanned-out buffer is read by the display controller, but the modifier
  // was chosen against what this shell can import -- on a tiler a disjoint set,
  // so a producer can be handed one it cannot even allocate, and then it never
  // starts (#642). The backend owns the plane table, so ask it to reconcile.
  // negotiate reports back whatever is left here.
  //
  // Both dma-buf kinds, not DRM_PLANE alone (#704). A backend that runs the
  // plane compositor puts *any* submitted dma-buf on a plane when one can be
  // allocated for the frame, whatever kind was granted -- the grant says what
  // the producer delivers, not where it lands. Reconciling only the DRM_PLANE
  // grant left an import-granted view holding a modifier no plane takes, so it
  // was composited every frame with nothing saying why. A backend with no
  // planes has no opinion and returns false, so this is a no-op there rather
  // than a worse modifier for sampling.
  if ((kind == IHS_PV_KIND_DRM_PLANE ||
       kind == IHS_PV_KIND_TEXTURE_DMABUF_IMPORT) &&
      format != nullptr) {
    const Backend* backend = BackendOf(user_data);
    if (backend != nullptr) {
      const uint64_t asked = format->modifier;
      if (backend->ReconcileScanoutModifier(format->fourcc,
                                            &format->modifier)) {
        ihs::log::info(
            "[ihs_pv] grant: no plane scans out fourcc {:#x} with modifier "
            "{:#x}; granting {:#x} instead",
            format->fourcc, asked, format->modifier);
      }
    }
  }
  auto* v = reinterpret_cast<IhsPluginView*>(view);
  // SOFTWARE_SHM: the host allocates the buffers (#721). Done before anything
  // changes, so a grant that cannot be honored leaves the old one in place.
  std::unique_ptr<ShmSlots> slots;
  if (kind == IHS_PV_KIND_SOFTWARE_SHM && format != nullptr) {
    if (ShmSlots::BytesPerPixel(format->fourcc) == 0) {
      format->fourcc = HostFourcc('X', 'R', '2', '4');  // XRGB8888
    }
    format->modifier = 0;  // LINEAR
    // No size yet: the grant has no buffers until the resize that gives it
    // one, which revokes it and renegotiates.
    if (v->shm_width != 0 && v->shm_height != 0) {
      IhsPvCapabilities caps{};
      caps.struct_size = sizeof(caps);
      HostQueryCapabilities(user_data, &caps);
      void* backend_gbm = nullptr;
      const uint64_t shm_device =
          ShmDevice(user_data, caps.render_device, &backend_gbm);
      slots = ShmSlots::Allocate(shm_device, backend_gbm, v->shm_width,
                                 v->shm_height, format->fourcc);
      if (slots == nullptr) {
        ihs::log::warn(
            "[ihs_pv] SOFTWARE_SHM grant refused: no {}x{} buffers on render "
            "device {:#x}{}",
            v->shm_width, v->shm_height, shm_device,
            backend_gbm != nullptr ? " or the backend's GBM device" : "");
        return IHS_PV_ERR_UNSUPPORTED;
      }
    }
  }
  DropShmGrant(v);
  if (kind == IHS_PV_KIND_SOFTWARE_SHM) {
    const std::lock_guard<std::mutex> lock(v->mutex);
    v->shm_granted = true;
    v->shm = std::move(slots);
    if (v->shm != nullptr) {
      if (out_shm_fd != nullptr) {
        *out_shm_fd = v->shm->fd(0);
      }
      if (out_shm_stride != nullptr) {
        *out_shm_stride = v->shm->stride();
      }
    }
  }
  // Reserving a DRM plane for the plane kind is wired with the submit path;
  // the texture-import kind needs no pull-side reservation.
  v->granted_kind = kind;
  return IHS_PV_OK;
}

void HostRevoke(void* /*user_data*/, IhsPlatformView* view) {
  auto* v = reinterpret_cast<IhsPluginView*>(view);
  DropShmGrant(v);
  v->granted_kind = IHS_PV_KIND_NONE;
}

uint32_t HostGrantDrmPlaneId(void* /*user_data*/, IhsPlatformView* view) {
  auto* v = reinterpret_cast<IhsPluginView*>(view);
  // The plane the compositor scanned this view out on at the last present, and
  // 0 while it is composited instead -- so a producer sees when its zero-GPU
  // path is not being honored.
  //
  // Either dma-buf grant, not DRM_PLANE alone (#704). Placement is decided per
  // frame for any submitted dma-buf, so an import-granted view is routinely on
  // a plane; reporting 0 for it described the grant rather than the placement,
  // which is what the caller is asking about. The other kinds cannot be on a
  // plane -- shm is CPU-filled, an image layer is sampled -- so they stay 0.
  if (v->granted_kind != IHS_PV_KIND_DRM_PLANE &&
      v->granted_kind != IHS_PV_KIND_TEXTURE_DMABUF_IMPORT) {
    return 0;
  }
  return v->drm_plane_id.load(std::memory_order_relaxed);
}

int HostGrantShmFd(void* /*user_data*/,
                   IhsPlatformView* view,
                   size_t* out_stride) {
  auto* v = reinterpret_cast<IhsPluginView*>(view);
  const std::lock_guard<std::mutex> lock(v->mutex);
  if (out_stride != nullptr) {
    *out_stride = v->shm != nullptr ? v->shm->stride() : 0;
  }
  return v->shm != nullptr ? v->shm->fd(0) : -1;
}

size_t HostGrantShmSlots(void* /*user_data*/,
                         IhsPlatformView* view,
                         int* out_fds,
                         const size_t max_fds,
                         size_t* out_stride) {
  auto* v = reinterpret_cast<IhsPluginView*>(view);
  const std::lock_guard<std::mutex> lock(v->mutex);
  if (v->shm == nullptr) {
    return 0;
  }
  for (size_t i = 0; i < max_fds && i < ShmSlots::kCount; ++i) {
    out_fds[i] = v->shm->fd(static_cast<uint32_t>(i));
  }
  if (out_stride != nullptr) {
    *out_stride = v->shm->stride();
  }
  return ShmSlots::kCount;
}

// Hand back a dup of the compositor's latest release fence for this view
// (#338), so a producer on an explicit-sync grant can wait on it before reusing
// a ring buffer. Only explicit-sync submits get a fence: ihs_pv_submit's
// contract keeps *out_release_fence_fd at -1 on implicit paths (where release
// rides the callback / native protocol), and a submit is implicit exactly when
// it carries no acquire fence. Also leaves it at -1 when there is no fence yet
// or the dup fails -- the producer then throttles conservatively rather than
// racing the compositor. A vk_image layer (@p vk_image) gets one either way:
// rendered on the shell's queue, it needs no acquire fence, and has no other
// release. Caller holds v->mutex (release_fence_fd is read here).
void HandBackReleaseFence(const IhsPluginView* v,
                          int acquire_fence_fd,
                          int* out_release_fence_fd,
                          const bool vk_image = false) {
  if (out_release_fence_fd == nullptr || (acquire_fence_fd < 0 && !vk_image) ||
      v->release_fence_fd < 0) {
    return;
  }
  const int fd = ::dup(v->release_fence_fd);
  if (fd < 0) {
    // Capture errno before the log call, which may clobber it, then log so an
    // explicit-sync stall is diagnosable, matching the acquire path.
    const int dup_errno = errno;
    ihs::log::warn(
        "[ihs_pv] dup(release_fence) failed (errno={}); producer throttles "
        "conservatively this frame",
        dup_errno);
    return;
  }
  *out_release_fence_fd = fd;
}

// The rest of a layer list, applied under the same hold of the view lock that
// swaps in layer 0, so no present can draw one layer's new frame over another's
// old one. Its frames and fences are owned here until ApplyLayerListLocked
// takes them; a submit that fails before that leaves them to the caller.
struct ExtraSubmit {
  uint32_t layer_id{0};
  IhsFrame frame{};
  int acquire_fd{-1};
  int* out_release_fd{nullptr};
  ICompositorSurface::LayerGeometry geom;
  // An image layer's EGLImage (frame then has no planes); EGL only.
  void* image{nullptr};
  bool image_external{false};
  // A vk_image layer's VkImage (frame then has no planes); Vulkan only.
  IhsVkImage vk_image{};
  bool has_vk_image{false};
};
struct LayerListUpdate {
  std::vector<ExtraSubmit> extras;
  bool applied{false};
};

// Copy a producer's frame into a full-size one. It may be built against an
// older, smaller IhsFrame: copying *in whole would read past the end of its
// object, and the trailing buffer_id (the import-cache key) would be garbage.
// Fields its struct did not reach read as zero, and a missing buffer_id is
// synthesised (see synth_buffer_id). False for a struct too small to carry the
// plane data, whose fds cannot be trusted either.
bool NormalizeFrame(IhsPluginView* v, const IhsFrame* in, IhsFrame* out) {
  *out = IhsFrame{};
  if (in == nullptr || in->struct_size < offsetof(IhsFrame, plane_stride) +
                                             sizeof(out->plane_stride)) {
    return false;
  }
  const size_t copy =
      in->struct_size < sizeof(IhsFrame) ? in->struct_size : sizeof(IhsFrame);
  std::memcpy(out, in, copy);
  out->struct_size = sizeof(IhsFrame);
  // buffer_id absent from the plugin's struct read as 0, which would key every
  // frame on one cache slot and freeze on the first. Give each such frame a
  // fresh id so it is imported rather than aliased.
  if (in->struct_size <
      offsetof(IhsFrame, buffer_id) + sizeof(out->buffer_id)) {
    out->buffer_id =
        v->rolling_buffer_id.fetch_add(1, std::memory_order_relaxed);
    v->synth_buffer_id.store(true, std::memory_order_relaxed);
  }
  return true;
}

#if IVI_HAVE_VULKAN
// Import an extra layer's frame, or reuse the cached import of its buffer_id.
// Consumes the frame's fds either way. Null when the import fails. A fresh
// import keeps scanout dups beside it, as layer 0's does. Caller holds
// v->mutex.
DmabufVulkanImporter::ImportedImage* ImportOrReuseVulkanLocked(
    IhsPluginView* v,
    const IhsFrame& frame) {
  const auto it = v->buffers.find(frame.buffer_id);
  if (it != v->buffers.end() && it->second.owns_image &&
      it->second.width == frame.width && it->second.height == frame.height) {
    CloseFrameFds(&frame);  // a redundant handle to the cached import
    return &it->second;
  }
  if (it != v->buffers.end()) {
    RetireVulkanImportLocked(v, frame.buffer_id);  // re-created at a new size
  }
  IhsPluginView::ScanoutBuffer sb;
  const bool scanout_ok = DupForScanout(frame, &sb);
  DmabufVulkanImporter::ImportedImage imported;
  if (!g_importer.Import(frame, &imported)) {
    CloseFrameFds(&frame);  // import left the fds untouched on failure
    CloseScanoutBuffer(&sb);
    return nullptr;
  }
  if (scanout_ok) {
    CloseScanoutBuffer(&v->scanout[frame.buffer_id]);
    v->scanout[frame.buffer_id] = sb;
  } else if (const auto sit = v->scanout.find(frame.buffer_id);
             sit != v->scanout.end()) {
    CloseScanoutBuffer(&sit->second);
    v->scanout.erase(sit);
  }
  return &v->buffers.emplace(frame.buffer_id, imported).first->second;
}

// The producer's own image for a vk_image layer, or the entry already kept
// for it under its buffer_id. Nothing is imported, so there is nothing a
// plane could be given: no scanout dup is kept. Null when the importer refuses
// it. Caller holds v->mutex.
DmabufVulkanImporter::ImportedImage* AdoptOrReuseVulkanLocked(
    IhsPluginView* v,
    const IhsVkImage& vk) {
  const auto it = v->buffers.find(vk.buffer_id);
  if (it != v->buffers.end() && !it->second.owns_image &&
      it->second.image == reinterpret_cast<VkImage>(vk.image)) {
    // The same image again. Never retired and re-adopted: that would release
    // it to the producer while this entry still shows it.
    return &it->second;
  }
  if (it != v->buffers.end()) {
    RetireVulkanImportLocked(v, vk.buffer_id);  // another image under the id
  }
  DmabufVulkanImporter::ImportedImage adopted;
  if (!g_importer.Adopt(vk, &adopted)) {
    return nullptr;
  }
  return &v->buffers.emplace(vk.buffer_id, adopted).first->second;
}
#endif

// Take a layer list's extra layers (or, for a plain ihs_pv_submit, drop them)
// in the same lock hold as layer 0. Caller holds v->mutex.
void ApplyLayerListLocked(IhsPluginView* v,
                          LayerListUpdate* update,
                          const bool vulkan) {
  (void)vulkan;
  v->layer0_hidden = false;
  if (update == nullptr) {
    v->ClearExtraLayersLocked();
    return;
  }
  std::vector<uint32_t> order;
  order.reserve(update->extras.size());
#if IVI_HAVE_EGL
  // Buffers whose release eventfd this submit already created, starting with
  // layer 0's. A buffer shown by two layers has one release: a second
  // HandBackReleaseEventfd would signal the first as stale.
  std::vector<uint32_t> released_here;
  if (!vulkan && v->pending_egl.valid) {
    released_here.push_back(v->pending_egl.frame.buffer_id);
  }
#endif
  for (ExtraSubmit& es : update->extras) {
    IhsPluginView::ExtraLayer& x = v->extra_layers[es.layer_id];
    order.push_back(es.layer_id);
    HandBackReleaseFence(v, es.acquire_fd, es.out_release_fd, es.has_vk_image);
#if IVI_HAVE_VULKAN
    if (vulkan) {
      if (x.acquire_fd >= 0) {
        close(x.acquire_fd);  // superseded before the compositor took it
      }
      x.acquire_fd = es.acquire_fd;
      if (v->deferred_retire.Resubmitted(es.frame.buffer_id)) {
        RetireVulkanImportLocked(v, es.frame.buffer_id);
      }
      auto* img = es.has_vk_image ? AdoptOrReuseVulkanLocked(v, es.vk_image)
                                  : ImportOrReuseVulkanLocked(v, es.frame);
      if (img != nullptr) {
        x.current = img;
        x.current_buffer_id = es.frame.buffer_id;
        x.current_frame = v->submit_seq;
        x.bottom_up = (es.frame.flags & IHS_PV_FRAME_BOTTOM_UP) != 0;
        x.layout = VK_IMAGE_LAYOUT_GENERAL;
        x.handoff_layout = es.has_vk_image ? es.vk_image.layout : 0;
        x.geom = es.geom;
      }
      continue;
    }
#endif
#if IVI_HAVE_EGL
    if (x.pending.valid) {
      // Superseded before it was ever drawn: unless a plane has it, nothing
      // else will release its slot.
      if (v->OwnsSupersededReleaseLocked(x.offer, x.pending)) {
        v->SignalRelease(x.pending.frame.buffer_id);
      }
      CloseFrameFds(&x.pending.frame);
      if (x.pending.acquire_fence_fd >= 0) {
        close(x.pending.acquire_fence_fd);
      }
    }
    x.pending = {};
    x.pending.frame = es.frame;     // takes the plane fds
    x.pending.frame.hdr = nullptr;  // HDR metadata is the view's, from layer 0
    x.pending.acquire_fence_fd = es.acquire_fd;
    x.pending.stash_seq = v->submit_seq;
    x.pending.reimport = v->deferred_retire.Resubmitted(es.frame.buffer_id);
    x.pending.geom = es.geom;
    x.pending.image = es.image;
    x.pending.image_external = es.image_external;
    x.pending.valid = true;
    const uint32_t bid = es.frame.buffer_id;
    if (std::find(released_here.begin(), released_here.end(), bid) ==
        released_here.end()) {
      v->HandBackReleaseEventfd(bid, es.out_release_fd);
      released_here.push_back(bid);
    } else if (const auto efd = v->release_efds.find(bid);
               efd != v->release_efds.end() && es.out_release_fd != nullptr) {
      // The same buffer again: hand back the same release, not a second one.
      // A sync_file from HandBackReleaseFence still wins over the eventfd, for
      // the reason given in HandBackReleaseEventfd.
      if (*es.out_release_fd < 0) {
        *es.out_release_fd = ::dup(efd->second);
      }
    }
#endif
  }
  // Layers missing from this list are gone.
  for (auto it = v->extra_layers.begin(); it != v->extra_layers.end();) {
    if (std::find(order.begin(), order.end(), it->first) == order.end()) {
#if IVI_HAVE_VULKAN
      if (it->second.acquire_fd >= 0) {
        close(it->second.acquire_fd);
      }
#endif
#if IVI_HAVE_EGL
      if (it->second.pending.valid) {
        if (v->OwnsSupersededReleaseLocked(it->second.offer,
                                           it->second.pending)) {
          v->SignalRelease(it->second.pending.frame.buffer_id);
        }
        CloseFrameFds(&it->second.pending.frame);
        if (it->second.pending.acquire_fence_fd >= 0) {
          close(it->second.pending.acquire_fence_fd);
        }
      }
#endif
      it = v->extra_layers.erase(it);
    } else {
      ++it;
    }
  }
  v->extra_order = std::move(order);
  update->applied = true;
}

// Swap in layer 0's frame (and, through @p update, the rest of the list).
// Consumes @p frame's fds and @p acquire_fence_fd on every path; @p update's
// only when it returns having applied it (update->applied).
int SubmitFrame0(void* user_data,
                 IhsPluginView* v,
                 const IhsFrame* frame,
                 int acquire_fence_fd,
                 int* out_release_fence_fd,
                 const uint32_t layer_id,
                 const uint64_t seq,
                 const ICompositorSurface::LayerGeometry& geom,
                 LayerListUpdate* update,
                 void* image0 = nullptr,
                 bool image0_external = false,
                 const IhsVkImage* vk_image0 = nullptr) {
  (void)vk_image0;
#if IVI_HAVE_VULKAN
  const bool vulkan_ready = g_importer.ready();
#else
  constexpr bool vulkan_ready = false;
#endif

#if IVI_HAVE_EGL
  if (!vulkan_ready && g_egl_importer.ready()) {
    // EGL backend: GL import is context-affine, so only stash the frame here
    // (on the plugin's thread); GetGlTextureName imports it on the raster
    // thread. The DRM scene path (GetDmabuf) forwards the acquire fence to the
    // plane's IN_FENCE_FD for explicit sync; the GL-texture fallback has no
    // plane fence, so GetGlTextureName CPU-waits on it before sampling. Stash
    // the fence with the frame for both.
    std::unique_lock<std::mutex> lock(v->mutex);
    ++v->submit_seq;
    v->presentation_sink->Submitted(v->submit_seq, seq);
    HandBackReleaseFence(v, acquire_fence_fd, out_release_fence_fd);
    if (v->pending_egl.valid) {
      // A frame the DRM scene path never took (superseded before it was
      // offered) is never scanned out, so no plane release will fire for it --
      // signal its release here so the producer reclaims that slot. A frame
      // that WAS delivered rides the plane release and must not be
      // double-signaled.
      if (v->OwnsSupersededReleaseLocked(v->offer0, v->pending_egl)) {
        v->SignalRelease(v->pending_egl.frame.buffer_id);
      }
      CloseFrameFds(&v->pending_egl.frame);  // superseded before import
      if (v->pending_egl.acquire_fence_fd >= 0) {
        close(v->pending_egl.acquire_fence_fd);
      }
    }
    v->pending_egl.frame = *frame;  // take ownership of the plane fds
    // Copy the HDR metadata contents while the plugin's pointer is still valid,
    // then null the retained pointer (it aims at plugin-owned memory).
    v->pending_egl.has_hdr = frame->hdr != nullptr;
    if (v->pending_egl.has_hdr) {
      v->pending_egl.hdr = *frame->hdr;
    }
    v->pending_egl.frame.hdr = nullptr;  // do not retain the plugin's hdr ptr
    v->pending_egl.acquire_fence_fd = acquire_fence_fd;  // ownership moves here
    v->pending_egl.stash_seq = v->submit_seq;
    v->pending_egl.reimport = v->deferred_retire.Resubmitted(frame->buffer_id);
    v->pending_egl.geom = geom;
    v->pending_egl.image = image0;
    v->pending_egl.image_external = image0_external;
    v->pending_egl.valid = true;
    v->layer0_id = layer_id;
    // Release retired frames this one pushed off screen. Checked here as well
    // as at import: a view on a KMS plane is fed through GetDmabuf and may
    // never reach GetGlTextureName.
    for (const uint32_t id : v->deferred_retire.ReleaseOffScreen(
             [v](uint32_t id) { return v->OnScreenEglLocked(id); })) {
      v->RetireEglImportLocked(id);
    }
    // Per-frame release eventfd: hand the producer a dup to wait on before it
    // reuses this ring slot; the compositor signals our copy from
    // OnScanoutRelease. A stale entry for this buffer_id (the producer reused
    // the slot without our having signaled) is retired first.
    v->HandBackReleaseEventfd(frame->buffer_id, out_release_fence_fd);
    ApplyLayerListLocked(v, update, /*vulkan=*/false);
    // Extra layers the list dropped may have been showing a retired frame.
    for (const uint32_t id : v->deferred_retire.ReleaseOffScreen(
             [v](uint32_t id) { return v->OnScreenEglLocked(id); })) {
      v->RetireEglImportLocked(id);
    }
    lock.unlock();  // don't call into the engine holding the view lock
    ScheduleEngineFrame(user_data);
    return IHS_PV_OK;
  }
#endif

#if !IVI_HAVE_VULKAN
  // No Vulkan importer compiled and EGL (if any) did not handle it: no backend
  // consumes the frame.
  (void)vulkan_ready;
  CloseFrameFds(frame);
  if (acquire_fence_fd >= 0) {
    close(acquire_fence_fd);
  }
  return IHS_PV_ERR_NO_BACKEND;
}
#else
  if (!vulkan_ready) {
    CloseFrameFds(frame);
    if (acquire_fence_fd >= 0) {
      close(acquire_fence_fd);
    }
    return IHS_PV_ERR_NO_BACKEND;
  }

  std::unique_lock<std::mutex> lock(v->mutex);
  ++v->submit_seq;
  v->presentation_sink->Submitted(v->submit_seq, seq);
  HandBackReleaseFence(v, acquire_fence_fd, out_release_fence_fd,
                       vk_image0 != nullptr);
  // A SOFTWARE_SHM submit always gets a release fence: its own eventfd, which
  // fires once a later frame replaced it and the composites that sampled it
  // are done (ShmSwitchedLocked).
  if (v->shm_granted) {
    v->HandBackReleaseEventfd(frame->buffer_id, out_release_fence_fd);
  }
  // What was shown until now, for a SOFTWARE_SHM view's release.
  const bool showed = v->current != nullptr;
  const uint32_t shown_id = v->current_buffer_id;
  // Stash this frame's acquire fence (a sync_file) for the compositor to wait
  // on before sampling; it supersedes any previous unconsumed one, since the
  // compositor only ever samples the latest submit (v->current). -1 is an
  // implicit-sync submit -- no acquire fence, the producer already made the
  // content ready -- which is the same condition under which
  // HandBackReleaseFence hands back no release fence.
  if (v->pending_acquire_fd >= 0) {
    close(v->pending_acquire_fd);
  }
  v->pending_acquire_fd = acquire_fence_fd;

  // Reap imports whose retire margin has elapsed. This runs on the plugin's
  // thread, so hand the free to the backend rather than destroying here — the
  // compositor may still be recording a frame that binds the image, which a
  // submit-count margin alone doesn't cover.
  for (auto rit = v->retired.begin(); rit != v->retired.end();) {
    if (v->submit_seq >= rit->reap_at) {
      if (v->backend_ != nullptr) {
        auto img = rit->image;
        v->backend_->ScheduleDeferredDestroy(
            [img]() mutable { g_importer.Destroy(&img); });
      } else {
        g_importer.Destroy(&rit->image);
      }
      rit = v->retired.erase(rit);
    } else {
      ++rit;
    }
  }

  if (v->deferred_retire.Resubmitted(frame->buffer_id)) {
    // Retired while on screen and now submitted again, possibly for a new
    // dma-buf: the cached import is stale, so import afresh.
    RetireVulkanImportLocked(v, frame->buffer_id);
  }
  const auto it = v->buffers.find(frame->buffer_id);
  if (vk_image0 != nullptr) {
    // The producer's own image: nothing to import and no fds to close.
    auto* img = AdoptOrReuseVulkanLocked(v, *vk_image0);
    if (img == nullptr) {
      return IHS_PV_ERR_INVALID;
    }
    v->current = img;
    v->current_buffer_id = frame->buffer_id;
    v->current_frame = v->submit_seq;
    v->current_bottom_up = (frame->flags & IHS_PV_FRAME_BOTTOM_UP) != 0;
    v->current_buffer_valid = false;  // no dma-buf, so never on a plane
  } else if (it != v->buffers.end() && it->second.owns_image &&
             it->second.width == frame->width &&
             it->second.height == frame->height) {
    // Known ring buffer, unchanged size: the submitted fd is a redundant handle
    // to the same memory. Close it and reuse the existing import -- and the
    // scanout dup taken when this id was first imported, which aliases the
    // same memory and is still live.
    CloseFrameFds(frame);
    v->current = &it->second;
    v->current_buffer_id = frame->buffer_id;
    v->current_frame = v->submit_seq;
    v->current_bottom_up = (frame->flags & IHS_PV_FRAME_BOTTOM_UP) != 0;
    v->current_buffer_valid = true;
  } else {
    // New ring id, or the plugin re-created this slot at a different size (a
    // resize): the cached import — if any — now aliases old memory of the wrong
    // dimensions, so retire it and import the submitted dma-buf. Otherwise
    // GetVulkanImage keeps handing the compositor the stale image and the blend
    // just scales it to the new view rect. The old import is retired (not freed
    // now) because a compositor present may still bind it this frame.
    if (it != v->buffers.end()) {
      v->retired.push_back({it->second, v->submit_seq + kImportRetireMargin});
      v->buffers.erase(it);
      // The scanout dup aliases the memory this import is being retired for,
      // so it goes now rather than on the import's reap margin -- the plane,
      // if any, holds its own reference.
      if (const auto sit = v->scanout.find(frame->buffer_id);
          sit != v->scanout.end()) {
        CloseScanoutBuffer(&sit->second);
        v->scanout.erase(sit);
      }
    }
    // Dup for scanout first: Import consumes the fds, and after it there is
    // nothing left to give a plane. A dup that fails is not fatal -- the view
    // is simply composited rather than placed -- so the frame still imports.
    // A SOFTWARE_SHM buffer is never placed (see GetDmabuf).
    IhsPluginView::ScanoutBuffer sb;
    const bool scanout_ok = !v->shm_granted && DupForScanout(*frame, &sb);

    DmabufVulkanImporter::ImportedImage imported;
    if (!g_importer.Import(*frame, &imported)) {
      CloseFrameFds(frame);  // import left the fds untouched on failure
      CloseScanoutBuffer(&sb);
      // Nothing will sample a frame that was not imported.
      if (v->shm_granted) {
        v->SignalRelease(frame->buffer_id);
      }
      return IHS_PV_ERR_INVALID;
    }
    if (scanout_ok) {
      CloseScanoutBuffer(&v->scanout[frame->buffer_id]);
      v->scanout[frame->buffer_id] = sb;
    } else {
      v->scanout.erase(frame->buffer_id);
    }
    // Import consumed plane_fd[0]; a single-plane RGB frame owns no other fds.
    auto pos = v->buffers.emplace(frame->buffer_id, imported).first;
    v->current = &pos->second;
    v->current_buffer_id = frame->buffer_id;
    v->current_frame = v->submit_seq;
    v->current_bottom_up = (frame->flags & IHS_PV_FRAME_BOTTOM_UP) != 0;
    v->current_buffer_valid = scanout_ok;
    // Synthesised ids never repeat, so every earlier entry is dead. Retire them
    // (the reap margin covers a compositor present still binding one) so the
    // cache holds just the current import rather than growing per frame.
    if (v->synth_buffer_id.load(std::memory_order_relaxed)) {
      for (auto bit = v->buffers.begin(); bit != v->buffers.end();) {
        if (bit->first != frame->buffer_id) {
          v->retired.push_back(
              {bit->second, v->submit_seq + kImportRetireMargin});
          if (const auto sit = v->scanout.find(bit->first);
              sit != v->scanout.end()) {
            CloseScanoutBuffer(&sit->second);
            v->scanout.erase(sit);
          }
          bit = v->buffers.erase(bit);
        } else {
          ++bit;
        }
      }
    }
  }

  // A retired frame that was on screen is off it now.
  for (const uint32_t id : v->deferred_retire.ReleaseOffScreen(
           [v](uint32_t id) { return OnScreenVulkanLocked(v, id); })) {
    RetireVulkanImportLocked(v, id);
  }
  if (showed) {
    v->ShmSwitchedLocked(shown_id, frame->buffer_id, /*fenced=*/true);
  }

  // The plugin re-rendered the buffer before submitting, so the compositor
  // transitions from GENERAL to read it. A spec-correct foreign-queue-family
  // acquire from the producer is the explicit-sync increment.
  v->current_layout = VK_IMAGE_LAYOUT_GENERAL;
  v->current_handoff_layout = vk_image0 != nullptr ? vk_image0->layout : 0;
  v->geom0 = geom;
  v->layer0_id = layer_id;
  ApplyLayerListLocked(v, update, /*vulkan=*/true);
  // A retired frame an extra layer was showing may be off screen now as well.
  for (const uint32_t id : v->deferred_retire.ReleaseOffScreen(
           [v](uint32_t id) { return OnScreenVulkanLocked(v, id); })) {
    RetireVulkanImportLocked(v, id);
  }
  lock.unlock();  // don't call into the engine holding the view lock
  ScheduleEngineFrame(user_data);
  return IHS_PV_OK;
}
#endif  // IVI_HAVE_VULKAN

// Whether a frame for @v may go on: any frame when the grant is not
// SOFTWARE_SHM, and otherwise only one of the grant's own buffers, described as
// it was granted. @in is the frame as submitted, @frame as normalized.
bool ShmFrameAccepted(IhsPluginView* v,
                      const IhsFrame* in,
                      const IhsFrame& frame) {
  const std::lock_guard<std::mutex> lock(v->mutex);
  if (!v->shm_granted) {
    return true;
  }
  const ShmSlots* slots = v->shm.get();
  const char* why = nullptr;
  if (slots == nullptr) {
    why = "the grant has no buffers yet";
  } else if (in->struct_size <
             offsetof(IhsFrame, buffer_id) + sizeof(IhsFrame::buffer_id)) {
    why = "the frame carries no buffer_id";
  } else if (frame.plane_count != 1 || frame.plane_offset[0] != 0 ||
             frame.plane_stride[0] != slots->stride() ||
             frame.width != slots->width() || frame.height != slots->height() ||
             frame.format.fourcc != slots->fourcc() ||
             frame.format.modifier != 0 /* LINEAR */) {
    why = "the frame does not describe a granted buffer";
  } else if (frame.buffer_id >= ShmSlots::kCount ||
             !slots->Matches(frame.buffer_id, frame.plane_fd[0])) {
    why = "the fd is not the granted buffer for that buffer_id";
  }
  if (why == nullptr) {
    return true;
  }
  ihs::log::warn("[ihs_pv] SOFTWARE_SHM submit rejected: {} (buffer_id {})",
                 why, frame.buffer_id);
  return false;
}

// ihs_pv_submit: one full-view layer, which also clears any layers a previous
// ihs_pv_submit_layers left above it.
int HostSubmit(void* user_data,
               IhsPlatformView* view,
               const IhsFrame* frame,
               int acquire_fence_fd,
               int* out_release_fence_fd) {
  ReportSubmitWindow();
  // Release fence (compositor -> producer, #338): -1 by default, replaced under
  // v->mutex in each backend path with a dup of this view's latest fence (see
  // HandBackReleaseFence). -1 stands until the first composite has run, or if
  // the dup fails; the producer owns and closes any fd handed back.
  if (out_release_fence_fd != nullptr) {
    *out_release_fence_fd = -1;
  }
  auto* v = reinterpret_cast<IhsPluginView*>(view);
  IhsFrame normalized{};
  if (!NormalizeFrame(v, frame, &normalized)) {
    // Rejected, and not closed: plane_count/plane_fd cannot be trusted.
    if (acquire_fence_fd >= 0) {
      close(acquire_fence_fd);
    }
    ihs::log::warn(
        "[ihs_pv] submit rejected: IhsFrame struct_size {} too small",
        frame != nullptr ? frame->struct_size : 0);
    return IHS_PV_ERR_INVALID;
  }
  if (!ShmFrameAccepted(v, frame, normalized)) {
    CloseFrameFds(&normalized);
    if (acquire_fence_fd >= 0) {
      close(acquire_fence_fd);
    }
    return IHS_PV_ERR_INVALID;
  }
  return SubmitFrame0(user_data, v, &normalized, acquire_fence_fd,
                      out_release_fence_fd, /*layer_id=*/0, /*seq=*/0,
                      ICompositorSurface::LayerGeometry{}, nullptr);
}

// The geometry a layer asks for, in the form the compositor draws with.
ICompositorSurface::LayerGeometry GeometryOf(const IhsLayer& l) {
  ICompositorSurface::LayerGeometry g;
  constexpr double kFixed = 65536.0;  // 16.16
  g.src = {l.src_x / kFixed, l.src_y / kFixed, l.src_w / kFixed,
           l.src_h / kFixed};
  const auto clamp = [](uint32_t v) {
    return static_cast<int32_t>(v > INT32_MAX ? INT32_MAX : v);
  };
  g.dst = {l.dst_x, l.dst_y, clamp(l.dst_w), clamp(l.dst_h)};
  g.transform =
      l.transform <= static_cast<uint32_t>(BufferTransform::kFlipped270)
          ? static_cast<BufferTransform>(l.transform)
          : BufferTransform::kNormal;
  g.opaque = l.opaque != 0;
  return g;
}

// The layer's image (1.16), or null for a frame layer or one built without
// the field.
const IhsImage* LayerImage(const IhsLayer& layer) {
  return layer.struct_size >=
                 offsetof(IhsLayer, image) + sizeof(const IhsImage*)
             ? layer.image
             : nullptr;
}

// The layer's vk_image (1.21), or null for any other layer or one built
// without the field.
const IhsVkImage* LayerVkImage(const IhsLayer& layer) {
  return layer.struct_size >=
                 offsetof(IhsLayer, vk_image) + sizeof(const IhsVkImage*)
             ? layer.vk_image
             : nullptr;
}

// Whether the active backend samples vk_image layers: a Vulkan one, whose
// device the producer's image was made on.
bool SamplesVkImageLayers() {
#if IVI_HAVE_VULKAN
  return g_importer.ready();
#else
  return false;
#endif
}

// Whether the active backend binds image layers: an EGL one.
bool SamplesImageLayers() {
#if IVI_HAVE_EGL
#if IVI_HAVE_VULKAN
  if (g_importer.ready()) {
    return false;
  }
#endif
  return g_egl_importer.ready();
#else
  return false;
#endif
}

// ihs_pv_submit_layers. libihs_shared has validated the list's shape; this
// owns every fd in it from here, on every path.
int HostSubmitLayers(void* user_data,
                     IhsPlatformView* view,
                     const IhsLayer* layers,
                     const size_t layer_count,
                     const uint64_t seq,
                     int* out_release_fence_fds) {
  ReportSubmitWindow();
  auto* v = reinterpret_cast<IhsPluginView*>(view);
  const auto close_from = [&](size_t first) {
    for (size_t i = first; i < layer_count; ++i) {
      CloseFrameFds(layers[i].frame);
      if (layers[i].acquire_fence_fd >= 0) {
        close(layers[i].acquire_fence_fd);
      }
    }
  };
  bool shm = false;
  {
    const std::lock_guard<std::mutex> lock(v->mutex);
    shm = v->shm_granted;
  }
  if (shm) {
    ihs::log::warn(
        "[ihs_pv] submit_layers rejected: a SOFTWARE_SHM view submits with "
        "ihs_pv_submit");
    close_from(0);
    return IHS_PV_ERR_UNSUPPORTED;
  }
  if (layer_count == 0) {
    {
      const std::lock_guard<std::mutex> lock(v->mutex);
      v->ClearExtraLayersLocked();
      v->layer0_hidden = true;
    }
    ScheduleEngineFrame(user_data);
    return IHS_PV_OK;
  }
  // A layer_id twice would make two layers share one layer's state.
  for (size_t i = 0; i < layer_count; ++i) {
    for (size_t j = i + 1; j < layer_count; ++j) {
      if (layers[i].layer_id == layers[j].layer_id) {
        ihs::log::warn("[ihs_pv] submit_layers rejected: layer_id {} repeats",
                       layers[i].layer_id);
        close_from(0);
        return IHS_PV_ERR_INVALID;
      }
    }
  }
  // Image layers (1.16) are only sampled on an EGL backend.
  bool any_image = false;
  for (size_t i = 0; i < layer_count; ++i) {
    any_image = any_image || LayerImage(layers[i]) != nullptr;
  }
  if (any_image && !SamplesImageLayers()) {
    ihs::log::warn(
        "[ihs_pv] submit_layers rejected: image layers need an EGL backend");
    close_from(0);
    return IHS_PV_ERR_UNSUPPORTED;
  }
  // vk_image layers (1.21) only on a Vulkan backend.
  bool any_vk_image = false;
  for (size_t i = 0; i < layer_count; ++i) {
    any_vk_image = any_vk_image || LayerVkImage(layers[i]) != nullptr;
  }
  if (any_vk_image && !SamplesVkImageLayers()) {
    ihs::log::warn(
        "[ihs_pv] submit_layers rejected: vk_image layers need a Vulkan "
        "backend");
    close_from(0);
    return IHS_PV_ERR_UNSUPPORTED;
  }
  // Every frame here carries a buffer_id (libihs_shared checked), so none is
  // synthesised, and the synthesised-id pruning -- which would retire other
  // layers' imports -- stops applying to this view.
  v->synth_buffer_id.store(false, std::memory_order_relaxed);
  LayerListUpdate update;
  update.extras.resize(layer_count - 1);
  IhsFrame frame0{};
  for (size_t i = 0; i < layer_count; ++i) {
    IhsFrame* dst = i == 0 ? &frame0 : &update.extras[i - 1].frame;
    const IhsImage* image = LayerImage(layers[i]);
    const IhsVkImage* vk_image = LayerVkImage(layers[i]);
    if (image != nullptr || vk_image != nullptr) {
      // No planes: the frame names the buffer and its size, and the image is
      // what gets bound.
      *dst = IhsFrame{};
      dst->struct_size = sizeof(IhsFrame);
      dst->width = image != nullptr ? image->width : vk_image->width;
      dst->height = image != nullptr ? image->height : vk_image->height;
      dst->buffer_id =
          image != nullptr ? image->buffer_id : vk_image->buffer_id;
      for (int& fd : dst->plane_fd) {
        fd = -1;
      }
      continue;
    }
    if (!NormalizeFrame(v, layers[i].frame, dst)) {
      close_from(0);  // cannot happen past libihs_shared's check; be safe
      return IHS_PV_ERR_INVALID;
    }
  }
  for (size_t i = 1; i < layer_count; ++i) {
    ExtraSubmit& es = update.extras[i - 1];
    es.layer_id = layers[i].layer_id;
    es.acquire_fd = layers[i].acquire_fence_fd;
    es.out_release_fd =
        out_release_fence_fds != nullptr ? &out_release_fence_fds[i] : nullptr;
    es.geom = GeometryOf(layers[i]);
    if (const IhsImage* image = LayerImage(layers[i]); image != nullptr) {
      es.image = image->egl_image;
      es.image_external = image->external_oes != 0;
    }
    if (const IhsVkImage* vk_image = LayerVkImage(layers[i]);
        vk_image != nullptr) {
      es.vk_image = *vk_image;
      es.vk_image.struct_size = sizeof(IhsVkImage);
      es.has_vk_image = true;
    }
  }
  const IhsImage* image0 = LayerImage(layers[0]);
  const int rc = SubmitFrame0(
      user_data, v, &frame0, layers[0].acquire_fence_fd,
      out_release_fence_fds != nullptr ? &out_release_fence_fds[0] : nullptr,
      layers[0].layer_id, seq, GeometryOf(layers[0]), &update,
      image0 != nullptr ? image0->egl_image : nullptr,
      image0 != nullptr && image0->external_oes != 0, LayerVkImage(layers[0]));
  if (!update.applied) {
    close_from(1);  // layer 0 failed; the rest were never taken
  }
  return rc;
}

// Queue a plugin task on the platform runner's strand, the same one the
// registry's callbacks and ScheduleEngineFrame run on, so it is ordered with
// them. The task is the plugin's code; it does not touch the engine, so it
// needs no shutdown re-check on arrival.
int HostRequestRenegotiate(void* user_data, IhsPlatformView* view) {
  auto* state = static_cast<FlutterDesktopEngineState*>(user_data);
  if (state == nullptr) {
    return IHS_PV_ERR_NO_BACKEND;
  }
  TaskRunner* runner = state->platform_task_runner;
  if (runner == nullptr || runner->GetStrandContext() == nullptr) {
    return IHS_PV_ERR_NO_BACKEND;  // before start-up or after teardown
  }
  // Read the id now, on the caller's thread, while the producer's contract
  // still guarantees the view: the deferred half then carries only the id, so
  // a dispose between here and the strand leaves nothing dangling -- the
  // lookup simply misses. Capturing `view` would not survive that.
  // Exact: GetIdentifier widens the view's own int32_t id to the compositor
  // interface's 64-bit one.
  const auto id = static_cast<int32_t>(
      reinterpret_cast<IhsPluginView*>(view)->GetIdentifier());
  asio::post(*runner->GetStrandContext(), [state, id]() {
    // Through the registry rather than the view's callback directly, so this
    // takes exactly the path a host-initiated renegotiation takes (App's
    // output-change handler calls the same Renegotiate), including its
    // dispatch-outside-the-lock rule.
    PlatformViewRegistry* registry = state->platform_view_registry.get();
    if (registry == nullptr) {
      return;
    }
    if (!registry->Renegotiate(id)) {
      ihs::log::debug(
          "[ihs_pv] request_renegotiate: view {} is gone or has no "
          "renegotiate callback",
          id);
    }
  });
  return IHS_PV_OK;
}

// The producer is done with the dma-buf `buffer_id` names. Drop its imports
// now, or -- when it is on screen -- once a later frame supersedes it. Any
// thread, under the same dispose rule as submit.
int HostRetireBuffer(void* /* user_data */,
                     IhsPlatformView* view,
                     const uint32_t buffer_id) {
  auto* v = reinterpret_cast<IhsPluginView*>(view);
  const std::lock_guard<std::mutex> lock(v->mutex);
  // The plane path caches a framebuffer per scanout key. Tell it this one is
  // finished with, and move the id to a new generation, so that if it is
  // submitted again -- for this memory or another -- its frames reach a plane
  // under a new key and are imported afresh.
  if (v->retired_scanout_keys.size() >= IhsPluginView::kMaxRetiredScanoutKeys) {
    v->retired_scanout_keys.erase(v->retired_scanout_keys.begin());
  }
  v->retired_scanout_keys.push_back(ICompositorSurface::ScanoutKey(
      buffer_id, v->GenerationLocked(buffer_id)));
  v->BumpGenerationLocked(buffer_id);
  bool on_screen = false;
#if IVI_HAVE_VULKAN
  on_screen = on_screen || OnScreenVulkanLocked(v, buffer_id);
#endif
#if IVI_HAVE_EGL
  on_screen = on_screen || v->OnScreenEglLocked(buffer_id);
#endif
  if (!v->deferred_retire.Retire(buffer_id, on_screen)) {
    return IHS_PV_OK;  // dropped when superseded
  }
#if IVI_HAVE_VULKAN
  RetireVulkanImportLocked(v, buffer_id);
#endif
#if IVI_HAVE_EGL
  v->RetireEglImportLocked(buffer_id);
#endif
  return IHS_PV_OK;
}

IhsPvHost g_host{};

}  // namespace

void InstallPlatformViewHost(FlutterDesktopEngineState* engine_state) {
  if (engine_state == nullptr ||
      engine_state->platform_view_registry == nullptr) {
    return;
  }
  g_host.struct_size = sizeof(g_host);
  g_host.user_data = engine_state;
  g_host.register_factory = HostRegisterFactory;
  g_host.unregister_factory = HostUnregisterFactory;
  g_host.query_capabilities = HostQueryCapabilities;
  g_host.assets_path = HostAssetsPath;
  g_host.vulkan_context = HostVulkanContext;
  g_host.egl_context = HostEglContext;
  g_host.grant = HostGrant;
  g_host.revoke = HostRevoke;
  g_host.grant_drm_plane_id = HostGrantDrmPlaneId;
  g_host.grant_shm_fd = HostGrantShmFd;
  g_host.grant_shm_slots = HostGrantShmSlots;
  g_host.submit = HostSubmit;
  g_host.post_platform_task = HostPostPlatformTask;
  g_host.is_platform_thread = HostIsPlatformThread;
  g_host.retire_buffer = HostRetireBuffer;
  g_host.submit_layers = HostSubmitLayers;
  g_host.request_renegotiate = HostRequestRenegotiate;
  g_host.texture_registrar = HostTextureRegistrar;
  g_host.flutter_frame_clock = HostFlutterFrameClock;
  g_host.flutter_view_frame_clock = HostFlutterViewFrameClock;
  ihs_pv_set_host(&g_host);
  StartFrameClock(engine_state);

  // Bring up the dma-buf importer once, on this thread, from the backend's
  // Vulkan or EGL context — so the submit path (which runs off-thread) never
  // races an init. A backend provides exactly one of the two, so these are
  // independent (not else-if). Not-ready is fine: the view produces no frame.
  if (Backend* backend = BackendOf(engine_state); backend != nullptr) {
    (void)backend;
#if IVI_HAVE_VULKAN
    if (BackendVulkanContext vk{}; backend->GetVulkanContext(&vk)) {
      g_importer.Init(static_cast<VkInstance>(vk.instance),
                      static_cast<VkPhysicalDevice>(vk.physical_device),
                      static_cast<VkDevice>(vk.device),
                      vk.get_instance_proc_addr);
    }
#endif
#if IVI_HAVE_EGL
    // On an EGL backend, bring up the GL importer from the backend's
    // EGLDisplay. Only the entry points are resolved here (no GL context
    // needed); the imports themselves happen on the raster thread.
    if (BackendEglContext egl{}; backend->GetEglContext(&egl)) {
      g_egl_importer.Init(egl.display);
    }
#endif
  }
#if IVI_HAVE_VULKAN && IVI_HAVE_EGL
  ihs::log::debug(
      "[ihs_pv] platform-view host installed (dma-buf import: vulkan {}, egl "
      "{})",
      g_importer.ready() ? "ready" : "off",
      g_egl_importer.ready() ? "ready" : "off");
#elif IVI_HAVE_VULKAN
  ihs::log::debug(
      "[ihs_pv] platform-view host installed (dma-buf import: vulkan {})",
      g_importer.ready() ? "ready" : "unavailable");
#elif IVI_HAVE_EGL
  ihs::log::debug(
      "[ihs_pv] platform-view host installed (dma-buf import: egl {})",
      g_egl_importer.ready() ? "ready" : "unavailable");
#else
  ihs::log::debug(
      "[ihs_pv] platform-view host installed (no dma-buf import backend)");
#endif
}

void UninstallPlatformViewHost(const FlutterDesktopEngineState* engine_state) {
  if (engine_state == nullptr || g_host.user_data != engine_state) {
    return;
  }
  ihs_pv_set_host(nullptr);
  // The engine is going; a reader must not pace to it any longer.
  ivi::FrameClock::Instance().SetState(ivi::FrameClock::State::kNoEngine);
  ivi::ViewFrameClocks::Instance().Clear();
  ihs::log::debug("[ihs_pv] platform-view host removed");
}

void ReleasePlatformViewImports() {
#if IVI_HAVE_VULKAN
  g_importer.DrainPool();
#endif
}

size_t PooledPlatformViewImports() {
#if IVI_HAVE_VULKAN
  return g_importer.Pooled();
#else
  return 0;
#endif
}

#else  // !BUILD_COMPOSITOR

namespace {
IhsPvHost g_context_host{};
}  // namespace

// No compositor, so no platform views: only the context and asset queries, and
// the way onto the platform thread.
// Every other ihs_pv entry point finds its hook null and returns
// IHS_PV_ERR_UNSUPPORTED, as it did with no host installed.
void InstallPlatformViewHost(FlutterDesktopEngineState* engine_state) {
  g_context_host = IhsPvHost{};
  g_context_host.struct_size = sizeof(g_context_host);
  g_context_host.user_data = engine_state;
  g_context_host.vulkan_context = HostVulkanContext;
  g_context_host.egl_context = HostEglContext;
  g_context_host.assets_path = HostAssetsPath;
  g_context_host.post_platform_task = HostPostPlatformTask;
  g_context_host.is_platform_thread = HostIsPlatformThread;
  g_context_host.texture_registrar = HostTextureRegistrar;
  g_context_host.flutter_frame_clock = HostFlutterFrameClock;
  g_context_host.flutter_view_frame_clock = HostFlutterViewFrameClock;
  ihs_pv_set_host(&g_context_host);
  StartFrameClock(engine_state);
}

void UninstallPlatformViewHost(const FlutterDesktopEngineState* engine_state) {
  if (engine_state == nullptr || g_context_host.user_data != engine_state) {
    return;
  }
  ihs_pv_set_host(nullptr);
  // The engine is going; a reader must not pace to it any longer.
  ivi::FrameClock::Instance().SetState(ivi::FrameClock::State::kNoEngine);
  ivi::ViewFrameClocks::Instance().Clear();
  g_context_host = IhsPvHost{};
}

void ReleasePlatformViewImports() {}

size_t PooledPlatformViewImports() {
  return 0;
}

#endif  // BUILD_COMPOSITOR
