# wayland_vulkan backend

Vulkan presenter on Wayland. Pairs Mesa's `VK_KHR_wayland_surface` WSI
with the optional homescreen Vulkan compositor for platform views. This
README covers the parts that aren't obvious from the source — the
compositor-mediated vsync path, the present-mode lever, and the
profiler used to characterize them.

## Features

| Capability | Status | Toggle / scope |
|---|---|---|
| Vulkan presenter on `VK_KHR_wayland_surface` WSI swapchain | Built-in | `BUILD_BACKEND_WAYLAND_VULKAN` (default on) |
| Compositor-mediated vsync via `wp_presentation_feedback` | Built-in | `IVI_VK_VSYNC` (default on); needs `wp_presentation` + `CLOCK_MONOTONIC` |
| Wall-clock scheduler fallback | Built-in | Auto when vsync unusable / `IVI_VK_VSYNC=0` |
| Selectable swapchain present mode (`fifo`/`fifo_relaxed`/`mailbox`/`immediate`) | Built-in | `IVI_VK_PRESENT_MODE` (default `fifo`); falls back to FIFO if unadvertised |
| Vulkan compositor for platform-view layers | Opt-in | `BUILD_COMPOSITOR` |
| A view per extra `[[view.output]]`, each with its own surface and swapchain | Opt-in | `BUILD_COMPOSITOR` (see [Multi-view](#multi-view)) |
| Zero-copy dma-buf present path (bypasses WSI swapchain) | Experimental | `IVI_VK_DMABUF`; needs `zwp_linux_dmabuf_v1` v3+ and a renderable modifier |
| Explicit sync on the dma-buf path via `wp_linux_drm_syncobj` | Experimental | Auto when advertised + timeline semaphores; `IVI_VK_NO_EXPLICIT_SYNC` forces CPU fence |
| VkQueue host-access serialization (queue interposer) | Built-in | Always (embedder proc-address swap) |
| Vulkan share-context export to plugins (`GetVulkanContext`) | Built-in | Always once device is created |
| Per-frame cadence profiling (incl. `pipeline_*` beginFrame-to-present) | Opt-in | `IVI_VK_PROFILE` |
| Motion-to-photon profiling | Opt-in | `IVI_M2P_PROFILE` / `IVI_PROFILE` |

---

## Architecture

The `WaylandVulkanBackend` derives from the abstract [Backend](../backend.h)
interface. It brings up a Vulkan instance + device with the
`VK_KHR_wayland_surface` WSI, creates a swapchain against the view's
`wl_surface`, and drives `vkQueuePresentKHR` from the rasterizer thread. When
`BUILD_COMPOSITOR` is set it additionally owns a Vulkan `LayerCompositor` plus
backing-store pools for platform-view layers, and can optionally present via a
zero-copy dma-buf path that bypasses the WSI swapchain entirely.

The compositor — not the application — owns the scanout schedule on Wayland.
The vsync hook is the `wp_presentation_time` extension: a
`wp_presentation_feedback` object is minted before every commit and the
compositor returns the realized scanout timestamp. The `wp_presentation`
machinery lives in a Display-owned
[WaylandVsyncProvider](../../vsync/wayland_vsync_provider.h); the backend
forwards to it (gate, baton submit, feedback request, stop).

```mermaid
sequenceDiagram
    participant R as Flutter raster thread
    participant E as Display event_thread_
    R->>R: PresentCallback / PresentLayersImpl
    R->>E: RequestPresentationFeedback()
    R->>R: vkQueuePresentKHR (commits)
    Note over E: compositor scans out
    E->>E: on_feedback_presented(tv_ns, refresh)
    E->>E: update last_refresh_ns_
    E->>E: exchange vsync_baton_
    E->>E: store last_begin_frame_ns_
    E->>R: asio::post(strand, [&]{ OnVsync() })
```

### Vsync via `wp_presentation_feedback`

Architecturally identical to `wayland_egl`'s wiring — same baton dance,
same Display event-thread dispatch — but with two practical differences
that turn out to matter:

1. **The hook site is `vkQueuePresentKHR`, not `eglSwapBuffers`.** The
   feedback object must be minted before the `wl_surface.commit` baked
   into the present call. `RequestPresentationFeedback()` is called in
   both Vulkan present paths (`PresentCallback` for non-compositor
   builds, `PresentLayersImpl` for `BUILD_COMPOSITOR=ON`).

2. **Mesa's Vulkan WSI already does its own `wp_presentation_feedback`
   bookkeeping internally** — that's how `vkAcquireNextImageKHR` and
   `vkQueuePresentKHR` know when to block under `VK_PRESENT_MODE_FIFO_KHR`.
   So when the embedder ALSO requests feedback, the compositor sees
   two outstanding feedback objects per commit. This is harmless
   (compositors are spec-required to answer all of them), but it does
   mean our wiring isn't adding any compositor-side pacing intelligence
   that wasn't already in play. What our wiring *does* add is delivering
   the timestamps to the Flutter Engine — Mesa keeps them to itself.

The baton flow is shown in the Mermaid sequence diagram above.

`SetVsyncBaton` includes the same idle-wake kick as the EGL backend —
if no feedback is in flight (first frame, post-idle wake from input)
it drains the baton inline so Flutter doesn't sit forever waiting on
a commit that hasn't been scheduled.

### When `vsync_callback` is wired

`WaylandVulkanBackend::GetVsyncCallback()` returns `&VsyncTrampoline`
iff all three of:

1. The compositor advertised `wp_presentation`.
2. The announced `clock_id` is `CLOCK_MONOTONIC`.
3. `IVI_VK_VSYNC` is not `0`.

Otherwise it returns `nullptr` and the engine falls back to its
internal wall-clock scheduler. The decision is logged once at startup.

### Module responsibilities

- **Presentation.** `WaylandVulkanBackend` builds the `FlutterRendererConfig`
  (Vulkan), creates the `VK_KHR_wayland_surface` WSI swapchain against the
  view's `wl_surface`, and drives `vkQueuePresentKHR` from the rasterizer
  thread (`PresentCallback` for non-compositor builds, `PresentLayersImpl`
  under `BUILD_COMPOSITOR`).
- **Vsync.** The backend forwards to the Display-owned `WaylandVsyncProvider`:
  `GetVsyncCallback` gates on the three conditions above; `VsyncTrampoline` →
  `SetVsyncBaton`; `RequestPresentationFeedback` mints a per-commit feedback
  object; `StopVsyncMonitor` cancels outstanding objects before engine
  teardown.
- **Queue serialization.** `ihs::vulkan::QueueInterposer`
  (`../vulkan/queue_interposer.{h,cc}`) serializes host access to the single
  `VkQueue` shared between the Flutter raster thread, the platform thread and
  platform-view producers, via the embedder's
  `get_instance_proc_address_callback` proc-swap contract. `vkDeviceWaitIdle`
  holds every queue lock registered for the device, the engine's shutdown idle
  and the backend's own included. `vkQueueWaitIdle` does not hold the lock
  while it waits: it submits a fence with no batches under the lock and waits
  on the fence outside it, so a producer that idles the queue every frame does
  not park the engine's submits behind a full GPU idle.
  `IVI_VK_QUEUE_IDLE=locked` goes back to the driver's own idle under the
  lock.
- **Compositor (`BUILD_COMPOSITOR`).** `wl_vulkan::LayerCompositor`
  src-over-blends the Flutter layer stack into a slot image so platform-view
  layers under transparent Flutter overlays compose correctly;
  `VulkanBackingStore` (pooled via `BackingStorePool`) holds the engine's
  `VkImage` render targets and tracks their layout.
- **dma-buf present (`IVI_VK_DMABUF`).** `wl_vulkan::DmabufImage` /
  `WlDmabufBuffer` (`wl_dmabuf_present`) allocate modifier-tiled,
  dma-buf-exported `VkImage` slots wrapped as `wl_buffer`s;
  `NegotiateModifiers` intersects GPU-exportable modifiers with the
  compositor's advertised set; `wl_vulkan::ExplicitSync` (`wl_explicit_sync`)
  provides `wp_linux_drm_syncobj` producer/consumer sync.

### File map

| Path | Responsibility |
|------|----------------|
| [wayland_vulkan.h](wayland_vulkan.h) / [wayland_vulkan.cc](wayland_vulkan.cc) | `WaylandVulkanBackend` — Vulkan/WSI bring-up, swapchain present, vsync forwarding, present-mode selection, profiling, compositor + dma-buf present paths |
| [vulkan_backing_store.h](vulkan_backing_store.h) / [vulkan_backing_store.cc](vulkan_backing_store.cc) | `VulkanBackingStore` — device-local `VkImage` render target (optionally dma-buf-exported), layout tracking (`BUILD_COMPOSITOR`) |
| [wl_layer_compositor.h](wl_layer_compositor.h) / [wl_layer_compositor.cc](wl_layer_compositor.cc) | `LayerCompositor` — premultiplied src-over layer composition into a slot image (`BUILD_COMPOSITOR`) |
| [wl_dmabuf_present.h](wl_dmabuf_present.h) / [wl_dmabuf_present.cc](wl_dmabuf_present.cc) | `DmabufImage` / `WlDmabufBuffer` + `NegotiateModifiers` — modifier-tiled dma-buf slots and modifier negotiation (`IVI_VK_DMABUF`) |
| [compositor_mode.h](compositor_mode.h) | `CompositorMode` / `UsesCompositor` — the compositor or the root surface, from `--wayland-compositor` and whether Impeller is on |
| [dmabuf_feedback_start.h](dmabuf_feedback_start.h) | `StartDmabufFeedback` — where the compositor's modifiers come from: per-surface feedback (v4+), the bind's format events (v3), or none |
| [wl_explicit_sync.h](wl_explicit_sync.h) / [wl_explicit_sync.cc](wl_explicit_sync.cc) | `ExplicitSync` — `wp_linux_drm_syncobj` producer/consumer timeline sync for the dma-buf path |
| [wl_view_targets.cc](wl_view_targets.cc) | Added views (#964): a `VkSurfaceKHR` and swapchain per added view's `wl_surface`, and `present_view_callback` (`BUILD_COMPOSITOR`) |
| [shaders/](shaders/) | GLSL/SPIR-V shaders for the `LayerCompositor` blend pipeline |

### Threading model

Same as `wayland_egl`: the `on_feedback_presented` / `on_feedback_discarded`
listeners fire on [Display](../../wayland/display.h)'s `event_thread_`, so
`feedback_in_flight_` is guarded by a mutex and `OnVsync` is always posted via
the platform runner's strand (never inline). `RequestPresentationFeedback` runs
on the rasterizer thread. The `pipeline_*` profile is accumulated on the
rasterizer thread, kept separate from the event-thread cadence profile to avoid
a cross-thread race. The future refactor of moving Wayland dispatch onto the
platform task runner via asio applies here too. See the
[Architectural notes](#architectural-notes) for the per-commit feedback-object
lifecycle and the Mesa-internal-feedback duplication detail.

---

## Build steps

### Configure + build

The backend compiles when `BUILD_BACKEND_WAYLAND_VULKAN` is enabled (default
on). Platform-view composition (the `LayerCompositor` / backing-store sources)
and the experimental dma-buf present path additionally require
`BUILD_COMPOSITOR`.

```sh
cmake -B build -G Ninja -DBUILD_BACKEND_WAYLAND_VULKAN=ON
ninja -C build
```

### Build matrix

| Config | CMake flags | Present path compiled in |
|--------|-------------|--------------------------|
| Base Vulkan presenter | `BUILD_BACKEND_WAYLAND_VULKAN=ON` | `wayland_vulkan.cc`, `vulkan_queue_interposer.cc` (WSI swapchain present) |
| + platform-view compositor | `BUILD_BACKEND_WAYLAND_VULKAN=ON BUILD_COMPOSITOR=ON` | adds `vulkan_backing_store.cc`, `wl_layer_compositor.cc`, `wl_dmabuf_present.cc`, `wl_explicit_sync.cc` (enables `IVI_VK_DMABUF`) |
| + debug HUD | `... BUILD_COMPOSITOR=ON BUILD_HUD=ON` | adds the imgui Vulkan HUD (`VulkanHud`) |

### Toolchain compatibility

`wayland_vulkan.h` explicitly includes `<functional>` rather than relying on a
transitive include. This is required on Yocto dunfell (riscv64 / armv7), where
older toolchains do not expose `std::function` transitively through
`<condition_variable>`, `<mutex>`, or `<vector>` and the build otherwise stops
with `implicit instantiation of undefined template 'std::function<…>'`.

---

## Running

Runtime requires a Wayland compositor. For the compositor-mediated vsync path,
the compositor must advertise the `wp_presentation` global with a
`CLOCK_MONOTONIC` clock. When it does not, the backend logs the reason once and
falls back to Flutter's internal wall-clock scheduler. Mesa's Vulkan WSI
additionally requires `zwp_linux_dmabuf_v1` or `wl_drm` to allocate swapchain
images at all (see Known limitations).

Read logs on stderr; the vsync-wiring decision and profiling summaries are
emitted at `info` level.

### Env vars

| Env | Default | Effect |
|------|---------|--------|
| `IVI_VK_VSYNC` | (on) | `0` disables both the `vsync_callback` wiring AND the per-commit `wp_presentation_feedback` requests, falling back to Flutter's internal wall-clock scheduler. Use to bisect pacing regressions or to A/B against the no-feedback path. |
| `IVI_VK_PROFILE` | (off) | Anything non-empty enables per-frame cadence profiling. Every 60 frames the profiler logs `profile (n=60): fps=X mean_interval=Yus max_interval=Zus present_failures=N discarded=M refresh=Rus flags=0xF pipeline_mean=Lus pipeline_max=Lmaxus buckets[60Hz/30Hz/20Hz/slow/idle]=…`. `pipeline_*` measures beginFrame-to-present latency (time from the `frame_start_time` handed to Flutter via OnVsync to the next `vkQueuePresentKHR` return). |
| `IVI_M2P_PROFILE` | (off) | Anything non-empty enables the **motion-to-photon** (input-to-scanout) profiler. Joins kernel input time from `zwp_input_timestamps_v1` (pointer/touch) with compositor scanout time from `wp_presentation` feedback. Reports two latencies per window: **frame-accurate** — each input is attributed to the frame whose build cutoff (the baton's `frame_start_time`) is at or after it, i.e. the frame that actually rendered it, giving true `present − input`; and **floor** — `present − input` for the first scanout at or after the input, which under-counts by the engine pipeline depth. Every 120 presents logs `[wayland] motion->photon: frame-accurate p50=Xms p99=Yms max=Zms \| floor p50=xms p99=yms \| n=N dropped=D`, plus a session summary (both metrics) at teardown. The frame-accurate metric is the input-side complement of the `pipeline_*` (beginFrame-to-present) latency above: together they span input → build → present. `IVI_PROFILE` enables it too. |
| `IVI_VK_PRESENT_MODE` | `fifo` | One of `fifo`, `fifo_relaxed`, `mailbox`, `immediate`. Selects the swapchain present mode if the compositor advertises it; otherwise falls back to FIFO with a warn. See "Present-mode interaction" below — `mailbox` is the only setting where `vsync_callback`'s contribution becomes large. |
| `IVI_VK_DMABUF` | (off) | **Experimental** zero-copy dma-buf present path (see below). When set, and the compositor advertises a DRM format modifier this GPU can render into, the compositor path bypasses the WSI swapchain entirely: it blits the engine's frame into a modifier-tiled, dma-buf-exported `VkImage` and commits it as a `wl_buffer` (via `zwp_linux_dmabuf_v1`) directly on the `wl_surface`, so the compositor can promote the surface to a hardware plane. Off by default; falls back to the swapchain when unset or when no renderable modifier is shared. |
| `IVI_VK_NO_EXPLICIT_SYNC` | (off) | On the dma-buf path, force the CPU-fence producer sync instead of `wp_linux_drm_syncobj` explicit sync (see below). For bisecting / A-B'ing the timeline path; no effect on the swapchain path. |
| `IVI_VK_QUEUE_IDLE` | (fence) | `locked` makes an interposed `vkQueueWaitIdle` hold the queue lock across the driver's own idle, as it did before, instead of waiting on a fence outside the lock. For a driver that mishandles a fence submitted with no batches. Applies to every Vulkan backend. |

### Impeller

The backend presents one of two ways, chosen when the engine starts:

| `--wayland-compositor` | Skia | Impeller |
|---|---|---|
| `auto` (default) | compositor | root surface |
| `on` | compositor | compositor |
| `off` | root surface | root surface |

The compositor gives the engine a Vulkan backing store per layer and composites
them, platform views and the HUD included. The root surface gives it one
swapchain image a frame (`get_next_image` / `present_image`).

**Engines before 3.52 cannot render Impeller into a Vulkan backing store**
([flutter/flutter#187525](https://github.com/flutter/flutter/issues/187525),
fixed by [#193003](https://github.com/flutter/flutter/pull/193003), first in
3.52.0-0.1.pre).
They log `embedder.cc(1526)] Unimplemented` and `Could not create a surface
from an embedder provided render target`, and the window stays empty. The
engine offers no way to ask, so the backend looks in the loaded engine library
for the code that wraps the image. With it, `auto` takes the compositor under
Impeller as under Skia. Without it, `auto` keeps Impeller on the root surface
and says so once:

```
[WaylandVulkanBackend] Impeller: presenting through the root surface, not the
compositor: platform views are not drawn, and added views are refused. ...
```

`on` takes the compositor whatever the backend found, for an engine it reads
wrong, and `off` the root surface. Tested with 3.50.2 and 3.52.0-0.2.pre. It
is the same choice as drm-kms-vulkan's `--drm-compositor`.

Under Impeller the engine collects a backing store while the GPU is still
drawing into it, and calls the store's destruction callback when that is done.
A store goes back to the pool only then. Without `BUILD_COMPOSITOR` there is only
the root surface. Also `backend.wayland.compositor` in TOML and
`HOMESCREEN_WAYLAND_COMPOSITOR`.

On a Raspberry Pi, Impeller needs Mesa 26.3 or later; the backend logs a warning
on an older driver. See
[drm-kms-vulkan](../drm_kms_vulkan/README.md#impeller) for why. There, use Skia
or `wayland-egl`.

---

## Experimental: zero-copy dma-buf present (`IVI_VK_DMABUF`)

Patterned on the wayland-cxx-scanner `skia-vulkan-dmabuf` example. The default
present path renders through Mesa's `VK_KHR_wayland_surface` WSI swapchain, which
means Mesa owns pacing (our `vsync_callback` is invisible at the present layer),
needs `zwp_linux_dmabuf_v1`/`wl_drm` to allocate at all (`VK_ERROR_SURFACE_LOST`
otherwise), and under MAILBOX discards thousands of frames for latency. The
dma-buf path removes that layer:

1. `wl::DmabufFeedback` reports the compositor's modifiers: from per-surface
   feedback at v4+ (scanout-capable tranches and `main_device`), or at v3 from
   the bind's format/modifier events (one tranche, no scanout flag, no device).
   The scanout tranches' modifiers are used when there are any, else all of
   them; `NegotiateModifiers` intersects those with the modifiers this device
   can export for `B8G8R8A8_UNORM`/`XRGB8888`.
2. A ring of modifier-tiled, dma-buf-exported `VkImage` slots (`wl_dmabuf_present`),
   each wrapped as a `wl_buffer` via `zwp_linux_buffer_params`.
3. `PresentLayersDmabuf` blits the engine's backing-store layers into the current
   slot (reusing the swapchain blit, retargeted), synchronizes producer/consumer
   (explicit sync below, or a per-slot CPU fence), then attaches/damages/commits
   the `wl_buffer` — no `vkQueuePresentKHR`.
4. Explicit sync via `wp_linux_drm_syncobj` (`wl_explicit_sync`), when the
   compositor advertises the manager and the device has timeline semaphores +
   external-semaphore-fd. Instead of the CPU fence stalling the rasterizer until
   the blit finishes, the blit submit signals an acquire timeline (a
   `VK_SEMAPHORE_TYPE_TIMELINE` `VkSemaphore` imported — OPAQUE_FD — from a DRM
   syncobj); the compositor waits on that point before sampling. A second
   (release) syncobj the compositor signals is polled with a zero-timeout
   `drmSyncobjTimelineWait` to reclaim slots — the explicit-sync replacement for
   `wl_buffer.release`. The render node is opened from the device's
   `VkPhysicalDeviceDrmPropertiesEXT` (a Wayland client has no DRM master). Falls
   back to the CPU fence if any of this is unavailable; `IVI_VK_NO_EXPLICIT_SYNC`
   forces the fallback. Validated hazard-free under the Vulkan synchronization
   validation layer.
5. Refresh pacing via `wl_surface.frame`. Each commit arms a frame callback; the
   next present's rasterizer thread blocks until it fires (the compositor
   signaling it is ready for the next frame). This is the backpressure the
   swapchain path gets for free from `vkQueuePresentKHR` blocking at vblank under
   FIFO — without it the non-blocking dma-buf commit lets the rasterizer run
   free. The callback fires on the Display event thread; a `condition_variable`
   hands the signal to the rasterizer thread. The wait is bounded (100 ms), so an
   occluded/unmapped surface (whose callbacks stop firing) degrades to ~10 fps
   free-running instead of hanging. The callback proxy is retired in the backend
   destructor, which runs after `App::~App()` has already stopped Wayland event
   dispatch via `Display::StopEvents()`, so the retire cannot race `OnFrameDone`.
   Both swapchain paths arm the same callback before `vkQueuePresentKHR`, but
   when the wait runs out they do not acquire: no callback means the compositor
   is not showing the surface and will release no image, and a WSI that ignores
   the acquire timeout would block there for good (see Known limitations). The
   compositor path skips the frame. The root-surface path must hand the engine
   an image, so it hands it a scratch image of the swapchain's format and
   extent, and `PresentCallback` drops that frame.

   The callback is a late clock on a compositor that sends it after its repaint
   finishes rather than when it can take the next buffer: the rasterizer then
   waits out that repaint on top of the refresh. So when a ring slot is already
   released, the wait also ends once ¾ of a refresh has passed since the last
   commit (`FrameWaitDeadline` in `frame_wait.h`). Under ¾ but over ½ keeps two
   commits out of one repaint, where the first would be discarded. It applies
   only while callbacks are arriving (one within the last two refreshes): an
   occluded surface gets none but still has released buffers, and must keep
   degrading to the 100 ms cap. With no free slot, no recent callback, or
   before the first presentation reports the refresh period, the wait is the
   plain callback wait. On target hardware whose compositor sends
   the callback late, a gesture workload's input-to-display p95 went from
   56.9–59.4 ms to 50.8–51.4 ms (3.37–3.54 to 3.04–3.08 frames), with GPU busy
   unchanged, every frame still zero-copy, and none discarded. On an output
   where the callback is not late the change is neutral.

   With Mesa 25.0 or later and a compositor that offers `wp_fifo_manager_v1`
   (`WsiQueuesFrames` in `frame_wait.h`), the swapchain paths do not pace on the
   callback. Mutter sends it about 11 ms into a 16.7 ms refresh, which leaves a
   frame only the rest of the refresh for its GPU work. A frame then starts over
   one unanswered commit, or two while a third frame is in flight, as long as
   callbacks are arriving and an image is free (`MayStartFrame`). Any other WSI
   may wait for a frame callback of its own in the acquire or the present, with
   no time limit. Hiding the window would leave the rasterizer stuck there, as
   seen with Adreno's, so there they keep waiting for the callback first.

   In this mode the swapchain paths commit a frame long before the GPU has
   drawn it. Where
   frames then miss the refresh, `FrameQueueGovernor` tries a third commit in
   flight and keeps it if frames come clearly faster. That needs four swapchain
   images, and setting `IVI_WL_VSYNC_GRID_DEPTH` turns the choice off. Where
   frames fit but each waits a refresh behind the one before,
   `LateFrameCatchUp` leaves one out, which takes a refresh off the time to the
   screen. That needs `VK_KHR_external_semaphore_fd` to know when a frame was
   drawn, and works on the root-surface path only.

Surface damage is version-driven: `wl_surface.damage_buffer` (buffer coords) on a
v4+ surface, else `wl_surface.damage` (surface coords). ivi binds `wl_compositor`
at v3 today, so it takes the v1 path — calling `damage_buffer` on a v3 surface is
a **fatal protocol error** that disconnects the client.

Because the pacing tracks the compositor's own repaint cadence rather than a
fixed rate, the surface renders at whatever refresh the compositor drives it at.
Measured with a scrolling workload:

| Compositor | GPU | Refresh | fps |
| --- | --- | --- | --- |
| mutter (gnome-shell) | — | 60 Hz | ~59 |
| mutter (gnome-shell) | — | 240 Hz | ~235 (mean interval 4.24 ms) |
| gamescope (headless) | RADV Van Gogh (Steam Deck) | 120 Hz | ~118 |
| gamescope (headless) | RADV Van Gogh (Steam Deck) | 60 Hz | 59.0 |

0 present failures / 0 discarded / 0 protocol errors in every case, and the rate
follows a window dragged between two mixed-refresh mutter outputs.

**Status / limitations.** Renders continuously and correctly, paced to the
compositor's refresh, explicit-sync where available (else CPU fence), default-off,
no swapchain-path regression. Validated on mutter (gnome-shell) and gamescope
(Steam Deck, RADV Van Gogh); explicit sync is hazard-free under the Vulkan
synchronization validation layer on mutter/RADV. Not yet done: (a) not yet run
against a gamescope DRM session (headless only on the Deck). Platform-view layers
are not yet composited on this path.

## Present-mode interaction (the surprising part)

Profiling against KWin Wayland (wonderous-app, IVI_VK_PROFILE=1, 25s
sessions, 3 reps per cell) shows that under the default FIFO mode the
vsync_callback wiring **doesn't measurably move** the per-frame
interval histogram — but under MAILBOX it transforms the workload:

| Mode | Vsync | fps | 60Hz bucket | Discarded | pipeline_mean |
|---|---|---:|---:|---:|---:|
| `fifo` | ON | 56 ± 1 | 70-73% | 0 | 2.4-2.7ms |
| `fifo` | OFF | 55 ± 1 | 71-83% (wider variance) | 0 | — (no instrument) |
| `mailbox` | ON | 297-765 | 97-99% (artifact, see below) | 5957-17294 | 0.29-0.95ms |
| `mailbox` | OFF | 56-58 | 71-85% | 0 | — |

Three things worth understanding:

1. **Under FIFO, vsync_callback is invisible at the present layer.**
   Mesa's WSI already gates `vkAcquireNextImageKHR` / `vkQueuePresentKHR`
   strictly on compositor vblanks via its own internal feedback
   bookkeeping. The rasterizer can't outrun scanout regardless of
   what Flutter thinks the schedule is, so the present-interval
   histogram looks the same with or without our wiring. Justification
   for keeping the wiring on by default is parity with DRM and EGL +
   richer diagnostics in `IVI_VK_PROFILE` (the `flags`, `discarded`,
   `refresh`, and `pipeline_*` fields all require it).

2. **Under MAILBOX, vsync_callback is what lets Flutter exploit the
   lower-latency headroom.** Without it, Flutter's wall-clock scheduler
   produces ~60 frames/sec regardless of how willing the compositor
   is to drop them. With it, Flutter sees accurate vblank timestamps,
   schedules beginFrame immediately after each reported vblank, and
   the rasterizer runs at 300-700 fps. The compositor still presents
   at the panel's refresh rate; the "extra" frames are `discarded`
   (newer commit superseded them) and that's the point — input
   events get reflected in the next presented frame within one
   vblank, instead of waiting for an already-queued frame to age out.

3. **The MAILBOX "97-99% on-vblank" reading is partially a
   measurement artifact.** When the rasterizer fires
   `vkQueuePresentKHR` every ~1.3-3ms, every inter-present interval
   trivially lands in the ≤17ms bucket regardless of true compositor
   pacing — the bucket thresholds were calibrated against a 60Hz
   FIFO baseline. The real signal under MAILBOX is the
   `pipeline_mean` drop (2.5ms → ~0.5ms) and the rasterizer
   outpacing scanout: Flutter is reacting to vblanks within a
   millisecond instead of within a vblank-period.

For typical desktop / automotive workloads, FIFO + vsync ON is the
right default. MAILBOX + vsync ON is the right choice when input
responsiveness matters more than rasterizer power: telematics
dashboards reacting to vehicle data, low-latency map panning, etc.
MAILBOX + vsync OFF is a degenerate case — pick FIFO instead.

## Multi-view

A `[[view.output]]` entry after the first gives the engine another view on
another output, as on wayland-egl (see that backend's README): FlutterView
builds a window per entry, follows its output through hotplug, and routes
input by surface. On this backend each added view gets a `VkSurfaceKHR` and a
swapchain of its own, and the compositor config uses `present_view_callback`
(the engine refuses `FlutterEngineAddView` without it). View 0 presents
through `PresentLayersImpl` exactly as before.

- **Pacing.** View 0's surface paces the engine (presentation feedback, its
  present mode). An added view's swapchain is MAILBOX, else IMMEDIATE, so its
  present never waits on that surface's frame callback; a hidden added view
  does not hold up the others. Its acquire waits at most 100 ms, then skips
  that view's frame.
- **Building.** The swapchain is built on the raster thread at the first
  present after the view is created or resized, and freed (after a queue
  idle) when the view goes.
- **Content.** Backing stores are blitted in. A frame with a platform view
  is blended instead, as view 0's is, by a `LayerCompositor` of the view's own
  built at its first such frame (#965, ABI 1.29); for that the swapchain
  images are color attachments too, when the surface allows. The producers'
  acquire fences and release fence ride the view's submit, and its frames are
  reported presented at the view's present. The dma-buf present path
  (`IVI_VK_DMABUF`) is view 0's only.
- **Each display's clock.** Each added view's present takes
  `wp_presentation` feedback of its own, requested before
  `vkQueuePresentKHR` as view 0's is, whose presented time and refresh are
  that view's clock for `ihs_pv_flutter_view_frame_clock` (#966, ABI 1.30).
  It drives nothing: the engine's vsync is view 0's.

## Architectural notes

**Single-threaded vs platform-runner dispatch.** Same as
`wayland_egl`: the `on_feedback_presented` / `on_feedback_discarded`
listeners fire on `Display::event_thread_`, so `feedback_in_flight_`
is guarded by a mutex and `OnVsync` is always posted via the
platform runner's strand. The future refactor of moving Wayland
dispatch onto the platform task runner via asio applies here too.

**Per-commit feedback object.** Identical lifecycle to EGL —
`feedback_in_flight_` tracks outstanding objects so `StopVsyncMonitor`
can destroy them before engine teardown. Race-safe destroy in both
the listener paths and the shutdown path: the path that successfully
removes the object from `feedback_in_flight_` owns its destruction.

**Mesa's internal feedback dups our requests.** The compositor sees
two `wp_presentation_feedback` objects per commit — one minted by
the embedder, one by Mesa's WSI. The compositor answers both. No
behavioral impact, but `WAYLAND_DEBUG=client` traces show twice as
many feedback exchanges as committed frames; that's expected.

**`pipeline_mean` is an approximation under pipelining.** Flutter
maintains a small queue of in-flight frames. The instrument samples
`last_begin_frame_ns_` (the most recent `frame_start_time` handed
to `OnVsync`) against `vkQueuePresentKHR` return time, so a given
present may not correspond to the most recent OnVsync. The running
mean still tracks the difference between vsync-aware and wall-clock
scheduling under load — it's the right metric for comparing wiring
configurations, not for precise per-frame attribution.

---

## Diagnostics/Debug

- **`IVI_VK_PROFILE=1`** adds a log line every 60 presented frames with
  fps, mean/max interval, present failures, compositor discards, the
  compositor-reported refresh, a flag OR (`VSYNC|HW_CLOCK|HW_COMPLETION`),
  the `pipeline_*` beginFrame-to-present latency, and the 5-bucket histogram
  (matches the `wayland_egl` bucket thresholds). On clean shutdown the
  backend's dtor emits a one-line session summary covering the whole run.
- **`IVI_M2P_PROFILE=1`** (or `IVI_PROFILE=1`) enables the motion-to-photon
  profiler described in the Env vars table — frame-accurate and floor
  input-to-scanout latencies every 120 presents plus a teardown summary.
- **`WAYLAND_DEBUG=client`** gives the raw protocol trace. Expect **two**
  `wp_presentation_feedback` objects per commit (one from the embedder, one
  from Mesa's WSI) — see Architectural notes.
- **Vulkan synchronization validation layer** — the explicit-sync dma-buf
  path (`IVI_VK_DMABUF`) has been validated hazard-free under it on
  mutter/RADV.
- **Failed acquire** — `vkAcquireNextImageKHR: Timeout (N so far); the
  compositor has released no image, frame skipped` (logged on the first and
  every 60th) means the compositor held every swapchain image for the 1 s
  acquire timeout. The compositor path skips that frame, and the root-surface
  path asks again. Nothing is submitted against an image that was never
  acquired, so a producer sharing the queue is not stopped by it. See Known
  limitations for the usual cause.
- **Startup decision** — the `vsync_callback` wiring decision (`wp_presentation`
  advertised, `clock_id`, `IVI_VK_VSYNC`) and the dmabuf pre-flight warning are
  logged once at `info`/`warn` level.

---

## Benchmarks

Measured on KWin Wayland (Fedora 43, kernel 6.19, AMD RADV
RAPHAEL_MENDOCINO iGPU), `feat/vulkan-vsync-callback` branch,
running the flutter-wonderous-app bundle, 3 reps per configuration.
Window size 1024×768. Compositor's primary output 3440×1440 @ 60Hz.

### Methodology

`IVI_VK_PROFILE=1` adds a log line every 60 presented frames with
mean/max interval, present failures, compositor discards, the
compositor-reported refresh, a flag OR (`VSYNC|HW_CLOCK|HW_COMPLETION`),
the beginFrame-to-present latency mean+max, and the 5-bucket histogram
(matches the wayland_egl bucket thresholds). On clean shutdown, the
backend's dtor emits a one-line session summary covering the whole run.

The matrix above varies `IVI_VK_VSYNC` and `IVI_VK_PRESENT_MODE` so
the contribution of each lever is separable.

### Session summary — FIFO + vsync (default)

Aggregate across 3 sessions, ~75 seconds, ~4000 presented frames:

| Metric | Value |
|---|---:|
| Compositor refresh | 16.668 ms (60 Hz) |
| Weighted mean interval | ~17.5 ms (≈ 57 Hz under load) |
| Worst single interval | ~600-800 ms (engine pause / content load) |
| Compositor discards | 0 |
| Feedback flags (OR) | `0x7` (VSYNC \| HW_CLOCK \| HW_COMPLETION) |
| beginFrame-to-present mean | 2.4 - 2.7 ms |
| 60Hz on-vblank bucket | 69 - 73% |
| 30Hz bucket (one miss) | 26 - 29% |

The 60Hz bucket sits below the wayland_egl headline (97%) because the
Vulkan WSI's blocking interferes with Flutter's pacing during
interactive load — Flutter aims for the next vblank, Mesa releases
the swapchain image at the same instant, and the small extra
serialization shifts the bucket toward the 30Hz bracket. Steady-state
(idle scrolling, no input) the bucket recovers to mid-90s.

### Session summary — MAILBOX + vsync

| Metric | Value |
|---|---:|
| Compositor refresh | 16.668 ms (60 Hz) |
| Mean inter-present interval | ~1.3 - 3.4 ms (rasterizer outpaces scanout) |
| beginFrame-to-present mean | 0.29 - 0.95 ms (5-9× lower than FIFO) |
| Compositor discards | 5957 - 17294 per ~25s session |
| Frames per session | 7260 - 18720 |
| Feedback flags (OR) | `0x7` (still HW-vblank-confirmed) |

Discards are NOT failures — they're the deliberate effect of MAILBOX
replacing queued frames with newer ones. Each presented frame is still
hardware-vblank-aligned (`flags=0x7`); the difference is that the
*latest* state reaches the panel instead of the oldest queued state.

### Comparison to wayland_egl

| Aspect | wayland_egl | wayland_vulkan (FIFO) | wayland_vulkan (MAILBOX) |
|---|---|---|---|
| Vsync source | `wp_presentation_feedback` per commit | same | same |
| Backpressure | `eglSwapBuffers` blocks at commit time | `vkQueuePresentKHR` blocks on vblank | non-blocking; rasterizer runs free |
| Mesa-side feedback | n/a (EGL has no internal WSI feedback) | duplicates embedder request | duplicates embedder request |
| Typical 60Hz bucket | ~97% (steady) | ~70% (active load) | artifact bucket — see pipeline_mean instead |
| pipeline_mean | n/a (no instrument) | ~2.5 ms | ~0.5 ms |
| Discards under load | 0 (KWin) | 0 | thousands (expected) |
| Best for | balanced power / smoothness | parity with EGL, simplest model | low input-to-photon latency |

### Comparison to drm_kms_egl

DRM benchmark (from `shell/backend/drm_kms_egl/README.md`): amdgpu
RDNA / Polaris @ 240Hz, same wonderous bundle, `IVI_DRM_VSYNC=1`,
64,769-frame sample.

| Metric | DRM @ 240Hz | wayland_vulkan @ 60Hz FIFO | wayland_vulkan @ 60Hz MAILBOX |
|---|---:|---:|---:|
| Frame budget | 4.17 ms | 16.67 ms | 16.67 ms (compositor) |
| Native hit-rate | 98.0% | ~70% | n/a (artifact) |
| pipeline_mean | n/a | 2.5 ms | 0.5 ms |
| Discards | n/a (kernel can't drop) | 0 | thousands |

DRM and wayland_egl both have natural backpressure that bounds frame
rate to refresh. Vulkan under FIFO has *strict* backpressure that's
slightly more brittle under load. Vulkan under MAILBOX deliberately
gives up backpressure for input latency — different operating point.

---

## Known limitations / follow-ups

1. **VK_ERROR_SURFACE_LOST_KHR on compositors lacking dmabuf** — Mesa's
   Vulkan WSI requires either `zwp_linux_dmabuf_v1` or `wl_drm` to
   allocate swapchain images. Compositors built without dmabuf (some
   Weston/AGL configurations) will fail `vkGetPhysicalDeviceSurfaceFormatsKHR`
   with SURFACE_LOST. The backend pre-flights the dmabuf check at
   startup and emits a clear warning; if the assertion still fires,
   the failure exits cleanly with `exit(EXIT_FAILURE)` and a critical
   log line naming the missing protocol. See commit `dba2bef1`.
2. **MAILBOX discard rate is workload-dependent.** A wonderous-style
   animation-heavy bundle produces thousands of discards per session
   under MAILBOX. A static dashboard with infrequent updates would
   produce essentially zero. Discards aren't dropped frames — they're
   superseded ones — but they do represent GPU work that didn't
   reach the panel.
3. **Cross-clock translation not implemented** — same as wayland_egl,
   compositors announcing a `clock_id` other than `CLOCK_MONOTONIC`
   fall back to the wall-clock scheduler. Weston's headless backend is one:
   it announces `CLOCK_MONOTONIC_RAW`.
4. **FIFO stalls on headless Weston after long uptime** — under FIFO, Mesa's
   WSI stamps its timed commits (`wp_commit_timer_v1`) on `CLOCK_MONOTONIC`.
   Headless Weston reads them on `CLOCK_MONOTONIC_RAW`. The two drift apart
   over a host's uptime; after 12 days on one desktop they were 32.6 s apart.
   Weston then holds each timed commit until its time comes and releases no
   image, so acquires time out and frames are skipped (see Diagnostics). A
   compositor that presents on `CLOCK_MONOTONIC` is not affected. For headless
   test runs, `MESA_VK_WSI_PRESENT_MODE=mailbox` avoids it.
5. **Pre-existing tidy warnings on `wayland_vulkan.cc`** — three
   `bugprone-branch-clone` / `readability-inconsistent-declaration-parameter-name`
   complaints in `debugReportCallback`, `debugUtilsCallback`, and
   `CollectBackingStore` predate this work. The lint CI doesn't
   catch them because the lint workflow's build dir uses the EGL
   backend; left for a separate cleanup PR.
6. **Adreno's WSI ignores the acquire timeout.** On an SA8155P (Adreno 640,
   Weston ivi-shell), `vkAcquireNextImageKHR` with all images held waits in
   `wl_display_dispatch_queue` for a release well past its 1 s timeout, and
   `vkDestroySwapchainKHR` waits on the compositor in the same way. An
   ivi-shell surface not yet placed on a layer is never shown, so its images
   never come back, and SIGINT used to hang shutdown in both places. The
   swapchain paths no longer acquire for a frame that gets no frame callback
   (refresh pacing above). Detaching the surface's buffer does not free the
   destroy: the compositor releases it and the WSI still waits. So when the
   last commit went unanswered and no frame callback has come in a second, the
   destructor leaves the swapchain to process exit and logs it. Its device,
   surface and instance are left with it: destroying any of them while the
   swapchain lives is invalid usage, which validation reports as
   `VUID-vkDestroyDevice-device-05137` for the swapchain and its images
   (#842). Everything else is still destroyed, since the queue was drained
   first.

---

## References

- [Backend interface](../backend.h) — display-target abstraction
- [Backend overview README](../README.md)
- [WaylandVsyncProvider](../../vsync/wayland_vsync_provider.h) — `wp_presentation` vsync source
- [wayland_egl backend README](../wayland_egl/README.md) — EGL comparison baseline / shared vsync wiring
- [drm_kms_egl backend README](../drm_kms_egl/README.md) — DRM comparison baseline
- [drm_kms_vulkan backend README](../drm_kms_vulkan/README.md) — Vulkan zero-copy KMS sibling
- [Display](../../wayland/display.h) — owns `event_thread_` and the vsync provider
- `VK_KHR_wayland_surface`, `VK_KHR_swapchain` — Vulkan WSI
- `wp_presentation_time`, `zwp_linux_dmabuf_v1`, `wp_linux_drm_syncobj`, `zwp_input_timestamps_v1` — Wayland protocol extensions
- wayland-cxx-scanner `skia-vulkan-dmabuf` example — dma-buf present path reference
