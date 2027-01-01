# drm_kms_vulkan backend

Drives the Flutter **Vulkan** renderer and presents the result on hardware
KMS planes via **zero-copy dma-buf import**, using the drm-cxx scene
abstraction. The session / modeset / seat / input stack is shared with the
[drm_kms_egl](../drm_kms_egl/README.md) backend (those translation units sit
below the pixel layer and are GL-free); only the renderer and the present path
differ.

Enable with `-DBUILD_BACKEND_DRM_KMS_VULKAN=ON`. **`-DBUILD_COMPOSITOR=ON` is
required** — the engine only reaches the present path through the Flutter
compositor's `CreateBackingStore` / `PresentLayers` callbacks.

## Features

| Capability | Status | Toggle / scope |
|---|---|---|
| Vulkan render + zero-copy dma-buf KMS scanout | ✓ | `-DBUILD_BACKEND_DRM_KMS_VULKAN=ON` + `-DBUILD_COMPOSITOR=ON` |
| Zero-copy gate (Vulkan 1.1 + dma-buf extension set + openable DRM node) | ✓ | Refuses cleanly at init with a diagnostic if unmet |
| Render-node-aware physical-device selection (vendor/name fallback) | ✓ | Picks the real GPU over a software ICD (llvmpipe) |
| Explicit DRM-format-modifier backing stores, exported as dma-buf | ✓ | `NegotiateModifiers` intersects GPU export ↔ plane `IN_FORMATS` |
| Triple-buffered, vsync-paced present (ring of scanout buffers) | ✓ | `avoid_backing_store_cache` + non-blocking page flips |
| Page-flip-locked Flutter vsync | ✓ | `IVI_DRMVK_VSYNC=0` for wall-clock fallback |
| At most one vsync per refresh, on the vblank | ✓ | `IVI_VSYNC_PACE=0` turns it off; see [`shell/vsync`](../../vsync/README.md#pacing-to-the-vblank) |
| Repaint window: composite and commit shortly before the vblank, adapting to missed vblanks | ✓ | `IVI_DRM_REPAINT_WINDOW_US` (default 5000; `0` composites at once); `IVI_DRM_REPAINT_WINDOW_ADAPT=0` keeps it fixed |
| Scanout rotation (0/90/180/270) | ✓ | `--drm-rotation`, on a plane that supports the angle; turned on the GPU otherwise (see Rotation) |
| Rotation-aware touch + HW cursor; per-device pointer transform | ✓ | `--input-transform` (shared DRM seat) |
| KMS HW cursor (drm-cxx / xcursor) | ✓ | Requires libxcursor (`HAVE_DRM_CURSOR`); `--disable-cursor` |
| libseat session, with direct-master fallback | ✓ | `LIBSEAT_BACKEND=seatd` forces the fallback |
| wayland-leased-drm: drive an externally-owned DRM fd | ✓ | Second `Create()` overload, lease fd + connector + revocation gate |
| Standalone zero-copy capability probe (`drm_kms_vulkan_probe`) | ✓ | `-DBUILD_DRM_KMS_VULKAN_PROBE=ON` (implied by the backend) |
| Debug HUD (imgui Vulkan) | ✓ | `-DBUILD_HUD=ON`; `IVI_HUD` / `[hud].enable`; explicit-sync path |
| DCC / tiled scanout consumption in the unrotated path | deferred | Advertised in the negotiated set, not yet driving allocation |

---

## Architecture

```mermaid
flowchart TD
    FE[FlutterEngine]

    FE -->|Vulkan renderer config| RC["GetNextImage / PresentImage<br/>(stubs — never called on compositor path)"]
    FE -->|compositor callbacks| VDB

    subgraph VDB[VulkanDrmBackend]
        DEV["VkInstance 1.1 + VkDevice<br/>DeviceCaps (zero-copy gate)"]
        BS["VulkanBackingStore ×N<br/>exported modifier VkImage → dma-buf"]
        SCENE["drm-cxx LayerScene<br/>single persistent layer"]
        CUR["DrmCursor (HW cursor)"]
        VS["IVsyncProvider + async flip reader"]
        DEV --> BS
        BS --> SCENE
    end

    subgraph SHARED["shared with drm_kms_egl (GL-free)"]
        SESS["DrmSession (libseat)"]
        SEAT["DrmSeat (libinput + xkb)"]
        SESS --> SEAT
    end

    BS -->|drmModeAddFB2WithModifiers| CARD["/dev/dri/cardN<br/>primary plane scanout"]
    SCENE --> CARD
    SESS --> CARD
    VS -->|page-flip event| SCENE
```

The backend brings up a Vulkan 1.1 instance and selects a physical device that
can do zero-copy dma-buf scanout, then opens the DRM device, takes master,
discovers the scanout target, and builds the `LayerScene` the present path
commits onto. Each Flutter backing store is an exported modifier `VkImage`
scanned out zero-copy on the primary plane. Session / modeset / seat / input
are reused verbatim from the EGL backend; only the renderer and present path
differ.

**How it works, step by step:**

1. **Device bring-up.** Creates a Vulkan 1.1 instance and selects a physical
   device that can do zero-copy dma-buf scanout: render-node-aware when the
   device exposes a DRM node, vendor/name fallback otherwise (this is what
   picks the real GPU over a software ICD such as llvmpipe). The device is
   gated on **Vulkan 1.1** (the Flutter engine's Skia backend requires a 1.1
   device — a 1.0 device is rejected here so the backend refuses with a clear
   reason instead of the engine fatally aborting), a fixed set of extensions,
   and `timelineSemaphore`; if any are missing the backend refuses cleanly
   rather than handing back a backend that cannot present. Required device
   extensions:
   `VK_KHR_external_memory_fd`, `VK_EXT_external_memory_dma_buf`,
   `VK_EXT_image_drm_format_modifier`, `VK_EXT_queue_family_foreign`,
   `VK_KHR_external_semaphore_fd`, `VK_KHR_external_fence_fd`,
   `VK_KHR_synchronization2`.

2. **Scanout target.** Opens the KMS device read-only, finds a connected
   connector + its CRTC + primary plane, picks a mode (connector-preferred by
   default; see `--drm-mode`), and reads that plane's `IN_FORMATS` modifiers.
   `NegotiateModifiers` intersects the modifiers the GPU can export for the
   color format with those the plane can scan out.

3. **Backing stores.** Each Flutter backing store is a device-local `VkImage`
   allocated with an explicit DRM format modifier (`VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT`)
   and exported as a dma-buf. The image is handed to the engine already in
   `COLOR_ATTACHMENT_OPTIMAL`, which is the layout the Flutter Vulkan renderer
   expects on entry and leaves it in after rendering. `FlutterVulkanImage`
   only carries `{image, format}`, so all backing-store images use the
   vendored Vulkan headers and a single consistent dispatch.

4. **Present.** `avoid_backing_store_cache` is on, so the engine cycles through
   a small **ring of scanout buffers** (rendering into a free buffer while KMS
   scans another). A single persistent drm-cxx `LayerScene` layer presents
   whichever ring slot is ready; the framebuffer is imported once per slot and
   reused. Before each commit a barrier flushes the renderer's color writes
   (`COLOR_ATTACHMENT_OPTIMAL` → `GENERAL`) so the scanout engine sees the
   frame. Commits are **vsync-paced**: the first is a blocking modeset, the
   rest are non-blocking page flips drained against the DRM fd, giving
   tear-free triple-buffered present.

   The Vulkan renderer config also supplies `get_next_image` / `present_image`.
   The compositor path never calls them. When no compositor is offered they
   are the present path: the engine renders into a scanout slot and hands it
   back, and the backend commits it the same way. See
   [Impeller](#impeller) for when that happens.

### Impeller

Impeller presents two ways here, and which one runs decides whether platform
views reach a KMS plane.

| `--drm-compositor` | Skia | Impeller |
|---|---|---|
| `auto` (default) | compositor | compositor on an engine that can (3.52 and later), else root surface |
| `planes` | compositor | compositor |
| `gl`, `root` | root surface | root surface |

**The compositor under Impeller needs engine support.** Engines before 3.52
cannot render Impeller into a Vulkan backing store: the embedder logs
`Unimplemented` and nothing is presented
([flutter/flutter#187525](https://github.com/flutter/flutter/issues/187525),
fixed by [#193003](https://github.com/flutter/flutter/pull/193003), first in
3.52.0-0.1.pre). The engine offers no way to ask, so the backend looks in the
loaded engine library for the code that wraps the image: with it `auto` takes
the compositor, without it the root surface, which works on either engine.
`planes` takes the compositor whatever the backend found. Tested with 3.50.2
and 3.52.0-0.2.pre.

Added outputs (views 1..N) follow the same rule: under Impeller they need
an engine that can, or `--drm-compositor planes`.

Under Impeller the engine collects a backing store while the GPU is still
drawing into it, and calls the store's destruction callback when that is done.
A scanout buffer is given to another frame only then.

Asking for `planes` on an engine without it is not silent. Such an engine takes
backing store after backing store and presents no layer from any of them --
measured: `present_layers` with `count=0` every frame, against `count=1`
carrying a Vulkan backing store on an engine that can -- and the backend says
so once:

```
[VulkanDrmBackend] the engine has taken 8 backing stores and presented no layer
from any of them. This engine cannot render Impeller into a Vulkan backing
store, so nothing will reach the panel. Drop --drm-compositor planes to present
through the root surface instead ...
```

**The root surface costs platform views.** There is no layer stack, so
platform-view content is composited into the one image instead of reaching its
own plane. The backend logs a warning when it takes that path.

**On a Raspberry Pi, Impeller needs Mesa 26.3 or later.** For some blend modes
Impeller reads the frame it is drawing, with a barrier inside the render pass
before each such draw. The Pi's Vulkan driver (V3DV) used to write the whole
multisampled frame to memory and read it back at each one
([mesa!43939](https://gitlab.freedesktop.org/mesa/mesa/-/merge_requests/43939)).
A Rive scene with 45 of them a frame ran at 2 fps on a Pi 5 with Mesa 26.2.2 and
at 60 with 26.3.3. Scenes without such blends are not affected. The backend logs
a warning on an older driver. There, use Skia
(`--engine-arg=--enable-impeller=false`) or `drm-kms-egl`.

With the newer driver, Flutter 3.50.4 can draw thin dark lines along the edges
and diagonals of areas blended that way, because its shader also averages samples
outside the triangle being drawn. Flutter 3.52 has the fix
([flutter#196197](https://github.com/flutter/flutter/pull/196197)). It removed
most of the lines on a Pi 5; a few short dashes remained.

Declaring the extensions is not optional either way: Impeller's capability
check reads the lists the embedder declares, so under Impeller the backend
enables `VK_KHR_surface`, one window-system extension and `VK_KHR_swapchain`,
although it creates no `VkSurfaceKHR` and presents only to KMS.

### Module responsibilities

- **`VulkanDrmBackend`** ([vulkan_drm_backend.cc](vulkan_drm_backend.cc),
  [vulkan_drm_backend.h](vulkan_drm_backend.h)) — the `Backend` implementation.
  `Create()` runs the Vulkan bring-up (instance → physical device → logical
  device + queues), then `SetupCompositor()` opens the DRM device, takes master,
  discovers the scanout target, and builds the `LayerScene`. Implements the
  Flutter compositor callbacks (`CreateBackingStore` / `CollectBackingStore` /
  `PresentLayers`) and the scanout hand-off barrier. Returns nullptr on failure;
  the caller treats null as a hard init failure and aborts, exactly as
  `drm_kms_egl` does. A second `Create()` overload drives an externally-owned
  DRM fd for wayland-leased-drm (lease fd + connector id + revocation gate),
  leaving the Vulkan side untouched.

- **`drm_kms_vulkan::VulkanBackingStore`**
  ([vulkan_backing_store.cc](vulkan_backing_store.cc),
  [vulkan_backing_store.h](vulkan_backing_store.h)) — a device-local `VkImage`
  allocated with an explicit DRM format modifier and exported as a dma-buf,
  ready for zero-copy KMS scanout. Owns the image, memory, view, and dma-buf fd;
  reads back the chosen modifier and per-plane layout for the framebuffer
  import. Exposes an address-stable `FlutterVulkanImage`.

- **`drm_kms_vulkan::ScanoutTarget`**
  ([drm_scanout_target.cc](drm_scanout_target.cc),
  [drm_scanout_target.h](drm_scanout_target.h)) — discovers the KMS scanout
  target (connected connector + CRTC + mode + primary plane + that plane's
  `IN_FORMATS` modifiers) read-only, without taking DRM master. A second
  overload probes an already-open lease fd, pinned to the leased connector.

- **`drm_kms_vulkan::NegotiateModifiers`**
  ([modifier_format.cc](modifier_format.cc),
  [modifier_format.h](modifier_format.h)) — intersects the modifiers the ICD can
  export for the color format with the plane's `IN_FORMATS`, ordered tiled-first
  with `LINEAR` last. `DescribeModifier` decodes a modifier to a readable label
  (e.g. `AMD(GFX10_RBPLUS 64K_R_X dcc=1 retile)`).

- **`drm_kms_vulkan::DeviceCaps` / `ProbeDeviceCaps`**
  ([device_caps.cc](device_caps.cc), [device_caps.h](device_caps.h)) —
  capability summary filled at bring-up and logged. `ProbeDeviceCaps` is the
  lightweight read-only zero-copy gate used by the probe tool (throwaway
  instance, no logical device). `DrmNodeNumber` resolves a DRM node path's
  (major, minor) to match a physical device's DRM node against the scanout
  device.

- **`drm_kms_vulkan_probe`** ([probe_main.cc](probe_main.cc)) — standalone
  exerciser for the zero-copy gate. Runs the same `ProbeDeviceCaps()` in
  isolation (no libseat / DRM master) and dumps every plane's advertised
  `IN_FORMATS` modifiers, decoded. Exit code mirrors the backend's contract:
  0 = gate passed, 1 = refused.

### File map

- [vulkan_drm_backend.cc](vulkan_drm_backend.cc), [vulkan_drm_backend.h](vulkan_drm_backend.h) — the `VulkanDrmBackend` backend: bring-up, compositor callbacks, present, vsync, HW cursor.
- [vulkan_backing_store.cc](vulkan_backing_store.cc), [vulkan_backing_store.h](vulkan_backing_store.h) — exported modifier `VkImage` → dma-buf backing store.
- [drm_scanout_target.cc](drm_scanout_target.cc), [drm_scanout_target.h](drm_scanout_target.h) — read-only KMS scanout-target discovery (path + lease fd).
- [modifier_format.cc](modifier_format.cc), [modifier_format.h](modifier_format.h) — modifier negotiation + human-readable modifier decode.
- [device_caps.cc](device_caps.cc), [device_caps.h](device_caps.h) — capability struct + zero-copy probe + DRM-node number resolution.
- [probe_main.cc](probe_main.cc) — `drm_kms_vulkan_probe` standalone gate/modifier dump tool.

Shared verbatim from [drm_kms_egl](../drm_kms_egl/README.md) (GL-free, below the
pixel layer): `scene_layer_source_vk.cc`, `drm_session.cc`, `driver_probe.cc`,
`drm_cursor.cc`, plus [shell/display](../../display/README.md)'s
`drm_display.cc` / `drm_output_provider.cc` / `drm_device_resolver.cc` /
`drm_mode_list.cc` and [shell/input](../../input/README.md)'s `drm_seat.cc`.

### Threading model

- **Main thread**: argv parse, backend `Create()`, engine bring-up.
- **Flutter rasterizer thread**: the compositor callbacks
  (`CreateBackingStoreImpl` / `PresentLayersImpl`) and every KMS commit. Slot
  state stays raster-thread-local.
- **Async flip-reader thread**: arms `drmHandleEvent` for the next page-flip
  event and, on completion (`OnFlipEvent`), returns the vsync baton with the
  kernel scanout time; touches no slot state.
- **DrmSession / DrmSeat dispatch threads**: reused from `drm_kms_egl` — libseat
  session events + udev hotplug, and libinput + xkb input.

The HW cursor is created against the compositor's DRM device and destroyed
before it, so it never outlives that device.

---

## Build steps

### Dependencies

Same DRM / GBM / seat / input stack as `drm_kms_egl`; on Ubuntu 24.04 /
Debian 13 / Fedora 41+:

```bash
sudo apt-get install -y \
  ninja-build cmake pkg-config \
  libdrm-dev libgbm-dev libinput-dev libudev-dev \
  libxkbcommon-dev libxcursor-dev libseat-dev
```

There is **no build-time Vulkan SDK / `libvulkan` dependency**: only the
vendored `third_party/Vulkan-Headers` are needed at build time. The Vulkan
loader and an ICD are resolved at runtime via the dynamic loader (see Running).

### Configure + build

```bash
cmake -GNinja -B cmake-build-debug-clang \
  -DCMAKE_BUILD_TYPE=Debug \
  -DBUILD_BACKEND_DRM_KMS_VULKAN=ON \
  -DBUILD_COMPOSITOR=ON

ninja -C cmake-build-debug-clang
```

`BUILD_BACKEND_DRM_KMS_VULKAN` can be enabled alongside other backends and
selected per view through the backend registry. `BUILD_COMPOSITOR=ON` is
**required** because presentation is reachable only through compositor callbacks.

### Build matrix

| Config | CMake flags | Present path compiled in |
|--------|-------------|--------------------------|
| Backend | `-DBUILD_BACKEND_DRM_KMS_VULKAN=ON -DBUILD_COMPOSITOR=ON` | Full Vulkan zero-copy scanout backend (+ `drm_kms_vulkan_probe`) |
| Probe only | `-DBUILD_DRM_KMS_VULKAN_PROBE=ON` | Just the standalone `drm_kms_vulkan_probe`, cross-buildable alongside any backend |

- **`BUILD_BACKEND_DRM_KMS_VULKAN`** — build the backend; implies the probe tool.
- **`BUILD_DRM_KMS_VULKAN_PROBE`** — build only the probe (device_caps + modifier_format have no shell/EGL/Wayland/DRM-master deps).
- **`BUILD_VULKAN_VALIDATION`** — vendor the Khronos validation layer so `-d` guarantees validation even on images with no system layer registry (off by default).
- **`BUILD_COMPOSITOR_DMABUF_EXPORT`** — export backing-store memory as a dma-buf fd for zero-copy plugins (requires `VK_KHR_external_memory_fd`; falls back silently).
- **`BUILD_HUD`** — compile the imgui Vulkan debug HUD (requires `BUILD_COMPOSITOR`).

### Optional features detected at configure time

- **libxcursor** missing → `HAVE_DRM_CURSOR` undefined, `drm_cursor.cc` not
  compiled, no HW cursor at runtime (logged at `message(STATUS …)`, build
  continues).

---

## Running

The backend needs **DRM master** on the scanout device. On an integrated
system it also needs the scheduling policy of the compositor it is displacing,
or it loses frames to preemption rather than to its own work — see
[docs/drm-kms-scheduling.md](../../../docs/drm-kms-scheduling.md). No pacing
flag is needed here: the raster thread already runs ahead of scanout, because
the present path renders into a ring of slots and waits for the previous flip
only at commit.

- `--drm-device <node>` — the KMS device with the connectors (the display
  controller, e.g. `card1` for vc4 on a Pi, not the render-only `v3d` node).
- `--drm-mode <W>x<H>[@<R>]` — select the scanout mode (`R` = integer refresh
  Hz; omitted = any). Unset uses the connector's preferred mode.

Session / DRM master:

- With a libseat seat (logind) the backend uses it automatically
  (`[DrmDisplay] libseat session active`).
- Without a usable seat (e.g. a plain SSH login or a console login with no
  logind seat), libseat's in-process builtin backend cannot grab the VT. Force
  the legacy direct-master path by setting **`LIBSEAT_BACKEND=seatd`** with no
  seatd daemon running: libseat fails to open the seat, `DrmSession::Open()`
  returns null, and the backend falls back to a direct `/dev/dri` open +
  `drmSetMaster`. Run from an active VT or as root.

Example (Pi, forcing the fallback and a specific mode):

```sh
LIBSEAT_BACKEND=seatd LD_LIBRARY_PATH=<bundle>/lib \
    homescreen --drm-device /dev/dri/card1 --drm-mode 1920x1080@60 -b <bundle>
```

The Vulkan loader and an ICD must be present at runtime (`libvulkan1` +
`mesa-vulkan-drivers` for V3DV on the Pi; the headers are vendored, so the
loader is dlopen'd, never linked).

### CLI Flags

| Flag | What it does |
|------|-------------|
| `--drm-device <node>` | KMS device with the connectors (display controller node) |
| `--drm-mode <W>x<H>[@<R>]` | Select the scanout mode (`R` = integer refresh Hz); unset = connector preferred |
| `--drm-rotation <0\|90\|180\|270>` | Rotate the scanout (see Rotation) |
| `--drm-compositor <auto\|planes\|gl\|root>` | Compositor (one plane per layer) or root surface; see [Impeller](#impeller) |
| `--drm-list-modes` | Report each connector's modes and which planes can rotate, then exit |
| `--input-transform "<name-substring>=<0\|90\|180\|270>[,flip-x][,flip-y]"` | Per-device pointer transform, matched on the libinput device-name substring (repeatable; first match wins) |
| `--disable-cursor` | Disable the KMS HW cursor |

### Repaint window

A present waits for the pending flip, then waits until a margin before the
next vblank, counted from the last flip. Only then does it composite,
taking each platform view's newest buffer, and commit. The flip lands on the
same vblank either way. A producer that renders just after each flip (a map
following the display) gets its frame into the present already waiting,
instead of a refresh later.

Only a frame with a platform view in it waits (#983). Nothing else in a frame
is latched late, and the wait is on Flutter's raster thread, which cannot
start its next frame meanwhile. The startup log names the window
(`repaint window 5000 us, widened after a missed vblank, ...`), and each
widening and the return to the base are logged.

The margin covers the composite and the commit:

- Too wide gives a producer less of the refresh to land in.
- Too narrow and the commit misses its vblank.

The window adapts. A commit whose flip misses the vblank it was meant for (the
composite, or a fence it waits on, needed more of the refresh) widens the window
by 1 ms, up to three quarters of a refresh. Only presents that arrived before
their window opened are judged: one that arrives later commits at once, and a
wider window would not have helped it. Flips on time ease it back toward its base over
a few seconds. The base is `IVI_DRM_REPAINT_WINDOW_US`, and
`IVI_DRM_REPAINT_WINDOW_ADAPT=0` keeps the window fixed at it. Producers read
the current window as `IhsPvCapabilities::latch_lead_ns`.

The window also leaves room for the composite. Each present reads how long the
last composite took on the GPU, from when its fence signaled, and waits for no
less than that plus 1.5 ms for the commit. A composite that needs more than
three quarters of a refresh fits no window, so then the present composites as
soon as it arrives, which leaves it most of the refresh. A Raspberry Pi 5
blending three platform views and their overlays into a 1280x1440 frame takes
about 12.5 ms; with a window it misses every vblank and runs at 30 Hz, and
without one it holds 60.

It applies to the blend path. The plane-layer path (`IVI_DRMVK_PLANE_LAYERS`)
picks platform-view buffers when it plans the frame, and does not wait.

With `IVI_DRMVK_PROFILE`, the stage profile's `wait` now covers the flip and
the window together. `test/unit_test/drm_backend_vkms_vk-test` measures the
effect on vkms: a present 1 ms after each flip, a producer submitting at 2 ms,
and each submit timed to the vblank that shows it.

### Mode changes

When the connector being driven is reconfigured (a hotplug uevent, say a
monitor swapped for one with a different preferred timing), the mode is
resolved again the way it was at startup and compared with the one on the
CRTC:

| The new mode differs by | What happens |
|-------------------------|--------------|
| Nothing | Nothing. |
| Timing only (same extent) | Adopted. The next present is a blocking modeset to the new timing, pacing moves to it, and the engine is told the new refresh rate. The scanout buffers are kept. |
| Extent | Adopted. The view is resized, and the first frame drawn at the new size replaces the scanout buffers and carries the modeset. Frames still drawn at the old size are dropped. |

If the display refuses the new timing, the modeset fails for that one frame
and the backend goes back to the timing it had. If it refuses a new extent,
the first output goes back to the one it had, and an additional output's frames
are dropped until its connector next changes.

### Additional outputs

One engine can drive more than one output of the card (#968), as
drm-kms-egl does. Each `[[view.output]]` after the first names a connector,
which becomes view 1, 2 and so on:

```toml
[[view]]
bundle = '/path/to/bundle'
  [[view.output]]
  name = 'HDMI-A-2'
  [[view.output]]
  name = 'HDMI-A-1'
  rotation = 90
  [view.backend]
  type = 'drm-kms-vulkan'
    [view.backend.drm]
    compositor = 'planes'
```

- The app has to draw every view: `runWidget` with a `View` per
  `FlutterView`, as `test/integration/multi_view_test` does. An app that
  calls `runApp` draws view 0 alone, and the other outputs stay as they were.
- Each output has its own CRTC, scanout buffers and preferred mode, drawn by
  the same Vulkan device. A connector with no CRTC left that can drive it is
  not added, and a warning says so.
- The first output's flips pace the engine; each other output's flips are
  its view's clock.
- An output's own `mode` (`<W>x<H>@<R>`) drives it at that mode, as
  `--drm-mode` does the first; one its display does not offer is warned about
  and the preferred mode used.
- An output's own `rotation` turns its picture, as `--drm-rotation` turns the
  first.
- A timing or extent change on an additional output's connector is adopted as
  above.
- A VT switch pauses and resumes every output. Platform views are known to
  every output.
- An additional output blends its layers into its primary plane
  (`IVI_DRMVK_PLANE_LAYERS` does not apply to it). With the debug HUD on it
  has a HUD of its own.
- Pointer and touch input reach each output's view, and the output the pointer
  is on shows the cursor: on its CRTC's cursor plane, or drawn into its frames
  where that cannot be had (a rotated output, for one). `x`, `y` and
  `touch_device` in its `[[view.output]]` place it and name its touch panel.
  A press or touch on a view gives that view focus
  (`FlutterEngineSendViewFocusEvent`).
- Only on the compositor path. Presenting through the root surface (Impeller
  on an engine before 3.52 without `compositor = 'planes'`, or
  `compositor = 'gl'`) has one view, and the other outputs are not added.
- An output on another card names it with `device`. That card is taken
  through the seat session (or opened, with master, when there is no seat),
  its scanout path is found by probing its planes, and it reads its own
  flips. A VT switch resumes each card's outputs on that card, and its
  connector changes are followed as the primary card's are. When the last of
  its outputs is unplugged the card is given up, so another process can drive
  it, and the first output to come back takes it again. If it cannot be had
  then, that is logged and tried again at the next connector event, or when
  the session is switched back to. The primary card is kept.

  ```toml
    [[view.output]]
    name = 'DSI-2'
    device = '/dev/dri/card1'
  ```

### Env vars

| Env | Default | Effect |
|------|---------|--------|
| `IVI_DRMVK_VSYNC` | (on) | `0` disables page-flip-locked vsync (falls back to the engine's wall-clock scheduler) |
| `IVI_VSYNC_PACE` | (on) | `0` answers every vsync request at once rather than at most one per refresh |
| `IVI_DRM_REPAINT_WINDOW_US` | `5000` | How far before the vblank a present composites and commits, in microseconds (the floor when it adapts); `0` composites as soon as Flutter presents |
| `IVI_DRM_REPAINT_WINDOW_ADAPT` | (on) | `0` keeps the repaint window fixed instead of widening it after a missed vblank |
| `IVI_DRMVK_PROFILE` | (off) | Enables per-frame cadence profiling (also enabled by the `IVI_PROFILE` umbrella) |
| `IVI_DRMVK_NO_EXPLICIT_SYNC` | (off) | Set to force the CPU-fence fallback instead of the explicit-sync (`IN_FENCE_FD`) scanout hand-off |
| `IVI_DRMVK_GPU_ROTATION` | (off) | Set to turn `--drm-rotation` on the GPU even where a plane could rotate (see Rotation) |
| `IVI_HUD` | (off) | Enable the debug HUD (also honored via `[hud].enable`); `BUILD_HUD` builds only |
| `LIBSEAT_BACKEND` | — | `seatd` (with no seatd daemon running) forces the direct-master fallback path |

---

## Hardware support

Zero-copy scanout requires a buffer that **both** the render GPU and the
display controller can use directly. What matters is whether the **display**
can address the render GPU's exported (MMU-mapped, possibly scattered) buffer —
either because it is the same device, or because the display has its own
address translation.

All rows below were validated on real hardware. The `Works` rows were confirmed
with a live run; the `Fails` / `Refuses` rows with `drm_kms_vulkan_probe` and/or
a live run. The negotiated set is logged decoded (e.g. `AMD(GFX10_RBPLUS
64K_R_X dcc=1 retile)`) — but note this lists what the plane *can* scan out, not
what is used: the backing stores are allocated **LINEAR** by default (a tiled,
non-DCC modifier only for a 90/270 rotation, which amdgpu requires; see
"Rotation" above; and a block layout on NVIDIA, see below). So DCC is advertised but not yet consumed — making it real is
a follow-on once the negotiated modifier drives allocation in the unrotated path.

| Platform | Render → display | Result |
| --- | --- | --- |
| amdgpu — desktop / iGPU (RADV) | one device, unified memory + IOMMU | **Works** — validated, tear-free; scans out LINEAR (DCC advertised, not yet used) |
| Steam Deck "Galileo" (Van Gogh, RADV) | RDNA2 APU, unified memory + IOMMU | **Works** — validated **end-to-end** (interactive, LINEAR zero-copy, triple-buffered, 1000+ frames). **Rotation** validated at `--drm-rotation 270` (upright landscape, tiled non-DCC scanout) with touchscreen, HW cursor, and trackpad input remapped (see "Rotation" / "Input on a rotated display") |
| Raspberry Pi 5 | `v3d` (V3D 7.x) → `vc4-drm`, display can address V3D buffers | **Works** — validated, tear-free at 3840×2160; scans out `BROADCOM(VC4_T_TILED)` |
| Raspberry Pi 4 | `v3d` (V3D 4.2) → `vc4-drm`, **no display IOMMU** | **Works** — via the contiguous scanout path (see below); validated at 1280×1440, ~42 fps (renderer-bound, not scanout-bound) |
| Arduino Uno Q | Adreno 702 via **virtio-gpu / gfxstream** (virtualized) → `msm_dpu` | **Fails** — virtgpu fails resource allocation under DRM master; Vulkan falls back to llvmpipe (see below) |
| NanoPC-T6 (rk3588) | Mali-G610 (blob, Vulkan 1.3) → `rockchip-drm` (vop2) | **Refuses** — vop2 planes want AFBC (on their Cluster/overlay planes); the Mali-blob Vulkan exports only `LINEAR`, so no common modifier |
| BeaglePlay (AM625) | PowerVR AXE-1-16M (Mesa `pvr`, Vulkan 1.2) → `tidss` display | **Works** — via linear contiguous scanout (see below), since Mesa `pvr` has no `VK_EXT_image_drm_format_modifier`; validated at 1600×900 with the Khronos validation layer clean. Needs access to `/dev/dma_heap/linux,cma` (see "Board setup") |
| i.MX 8M Plus | Vivante GC7000UL (VeriSilicon blob, Vulkan 1.3) → `imx-drm` | **Works** — via the contiguous scanout path, as linear images without modifiers and with CPU-fence sync, both chosen for the VeriSilicon driver (see below); validated at 3840×2160 with video |
| Jetson Orin | NVIDIA 540.4.0 → `nvidia-drm` | **Works** — scans out an NVIDIA block layout, since LINEAR comes out unreadable there (see below); validated at 2560×1440 with Impeller |

### Driver versions that matter

Some defects on this backend are not ours to fix and go away on a driver
update. Recorded here so the next person reading a bug report checks the
version before reading the code, and so "it works on my board" has a cause.

| Defect | Broken on | Fixed by | Workaround while older |
| --- | --- | --- | --- |
| v3dv refuses to import a dma-buf that v3d's own GBM allocated for the same image, whenever the image leaves under 64 bytes spare in its last page (#691, #598, #723; mesa/mesa#16524) | Mesa <= 26.1 on V3D | **Mesa 26.2.2** — v3d leaves four pages of headroom on what it exports, so the import is never short | `DmabufVulkanImporter` retries the import 64 bytes short. Out of spec (`VUID-vkBindImageMemory-size-01049`, `VUID-VkMemoryDedicatedAllocateInfo-image-02964`), so validation flags every imported frame; **inert** on 26.2.2, since it only runs after a refusal |

The fix above is on the *exporter* side, which is worth knowing because the
v3dv side also changed and looks like the fix but is not: 26.1 narrowed v3dv's
padding to images declaring `TRANSFER_SRC`, which this importer asks for, so
`VkMemoryRequirements::size` is still 64 bytes larger than the layout. The
headroom is what makes it import.

`tools/diag/dmabuf_import_probe` answers the question on any board without the
shell: it allocates through GBM, exports, and imports at `req.size`, sweeping a
height range because on a tiled modifier the failure covers a band of extents
rather than one. Non-zero exit if any extent was refused.

### Unified-memory GPUs (render device == scanout device)

On GPUs where one device both renders and scans out (e.g. **amdgpu**), the
exported modifier image is directly scannable. This is the simplest path.

### Split render/display SoCs

These have a separate render GPU and display controller (e.g. the Pi's `v3d` +
`vc4-drm`). The render GPU has its own MMU and backs `VkImage` allocations with
ordinary **shmem (scattered) pages**. Whether that buffer can be scanned out
depends on the **display** side:

- **Pi 5 (works).** The VideoCore VII display path can address the
  V3D-allocated buffer, so importing the V3D-exported dma-buf as a `vc4`
  framebuffer succeeds and it presents at 4K.
- **Pi 4 (works, by turning the buffer around).** The `vc4` display HVS has
  **no IOMMU**; it DMAs the framebuffer by physical address and can only scan
  **physically contiguous (CMA)** memory. Registering the scattered V3D buffer
  as a `vc4` framebuffer (`drmModeAddFB2WithModifiers`) returns **EINVAL**, at
  any resolution and regardless of the format/modifier (`vc4` advertises
  `LINEAR` `XRGB8888` and it is negotiated correctly) — the buffer's physical
  layout simply is not scannable. The backend detects that and allocates from a
  contiguous heap instead; see "Contiguous scanout" below.
  The kernel sometimes accepts a GPU buffer all the same, and then the display
  shows a copy made at that moment. So a platform view goes to a plane there
  (`IVI_DRMVK_PLANE_LAYERS`) only when its buffers come from a CMA heap or a
  V4L2 device, and is blended otherwise (#954).
- **NanoPC-T6 / rk3588 (refuses).** A second failure mode, independent of
  contiguity: the `rockchip-drm` vop2 display *has* an IOMMU, but its planes
  want a tiled/compressed **AFBC** modifier and reject the `LINEAR` import at
  any resolution. The render GPU (Mali-G610 blob) and the source only offer
  `LINEAR`, so there is no common scanout modifier. The display advertising an
  IOMMU is necessary but not sufficient — it must also accept a modifier the
  render GPU can export. The backend refuses cleanly here.
- **BeaglePlay / AM625 (works, linear).** A third case: the render GPU's
  Vulkan driver has no modifier extension *at all*. The PowerVR AXE-1-16M runs
  the upstream Mesa `pvr` driver -- a real Vulkan 1.2 device with
  `external_memory_dma_buf`, `external_memory_fd`, `queue_family_foreign` and
  timeline semaphores, but without `VK_EXT_image_drm_format_modifier` (or
  `synchronization2`). It cannot export a modifier image, so the backend goes
  straight to the contiguous heap and creates the scanout images as
  `VK_IMAGE_TILING_LINEAR`, with the layout the driver reports. See
  "Contiguous scanout". Mesa `pvr` is young; a later release with the modifier
  extension takes the ordinary path with no change here.
- **i.MX 8M Plus (works, with two driver quirks).** The `imx-drm` display
  cannot import what the Vivante GPU exports, so scanout comes from the
  contiguous heap, as on the Pi 4. The VeriSilicon Vulkan driver then needs two
  allowances, both keyed on its vendor ID (`0x10002`; the driver reports its
  `driverID` as `MESA_RADV`, so that cannot be used):
  - It lists `VK_EXT_image_drm_format_modifier` and reports LINEAR for every
    query -- the format list, its features, the created image -- but renders an
    explicit-LINEAR image in its own tiling, which the display scans out as
    stripes. The backend treats it as a GPU without modifiers and creates
    plain `VK_IMAGE_TILING_LINEAR` images, which render correctly.
  - Its exported `SYNC_FD` signals before the GPU's writes reach the buffer,
    so KMS flips onto a frame still being drawn and changing regions (video)
    flicker. The backend takes the CPU-fence path there;
    `--drm-explicit-sync=yes` still forces `IN_FENCE_FD`.
- **NVIDIA's proprietary driver (works, with one quirk).** It accepts a LINEAR
  scanout image but renders it in its own blocks, which the display reads as
  lines: the picture is unreadable at a normal frame rate, with nothing in the
  log. There the backing stores use the block layouts the plane takes. Any
  layout but LINEAR may stay compressed until the image is released to
  `VK_QUEUE_FAMILY_FOREIGN_EXT`, so every such frame is, on any driver. The
  choice is keyed on `driverID`, so Mesa's NVK keeps LINEAR.

**The `cma=` boot setting is not what fixes this.** CMA *size* governs how much
contiguous memory is available to allocate from; it has no effect on where V3D
allocates a `VkImage`. V3D never uses CMA (it has an MMU), so its buffers are
non-contiguous regardless of CMA capacity — the mismatch is the allocation
**source/layout**, not the CMA **size**. Raising `cma=` only matters once the
contiguous path below is in use and the ring needs the room.

### Contiguous scanout

When the display cannot import what the GPU exports, the backend inverts the
buffer ownership: it allocates the scanout buffer from a **contiguous dma-heap**
(`/dev/dma_heap/linux,cma` or whatever the board calls its CMA heap) and
**imports that one dma-buf into both sides** — into KMS as a framebuffer, and
into Vulkan as an explicit-modifier `VkImage` via
`VK_EXT_external_memory_dma_buf`. A GPU without
`VK_EXT_image_drm_format_modifier` cannot state a layout, so there the image is
`VK_IMAGE_TILING_LINEAR`, its row pitch comes from
`vkGetImageSubresourceLayout`, and the buffer and the framebuffer follow it. The engine then renders into the imported
image and the display scans the same memory. Still zero-copy; only the direction
of the hand-off changes.

**How it is chosen.** With one exception, not by a driver allowlist — the
hardware answers for itself. Compositor setup already allocates one mode-sized backing store and
tries to import it as a KMS framebuffer, to fail cleanly rather than discover a
problem per-frame. That probe is the predicate: if it fails, the contiguous path
is tried and adopted only if *its* probe scans in. A board where the ordinary
exported path works never allocates from a heap and is unaffected. The choice is
logged:

```
[VulkanDrmBackend] the display cannot import the GPU's exported buffers;
                   scanning out of the 'linux,cma' contiguous heap instead
```

The exception is `vc4` on a display with no IOMMU (a Pi 4; a Pi 5 has one,
which the backend reads from sysfs). Its answer to the probe means nothing: the
kernel also accepts a GPU buffer that happens to be contiguous, or one it must
first copy to memory the display can reach. Later buffers are then refused, or
the screen stays black. The backend skips the probe there and logs:

```
[VulkanDrmBackend] the vc4 display has no IOMMU; scanning out of the
                   'linux,cma' contiguous heap
```

**Buffers are deliberately over-allocated by one page.** An importing driver may
add a read-ahead allowance to the size it demands of a foreign dma-buf and
refuse anything smaller. Mesa's `v3dv` does: `v3dv_AllocateMemory` rounds the
request up by `V3D_TFU_READAHEAD_SIZE` and `device_import_bo` then rejects any
fd shorter than that, so a buffer sized exactly to the framebuffer — which is
already page-aligned — is always one page short and fails with
`VK_ERROR_INVALID_EXTERNAL_HANDLE`. A whole page of slack covers any such
allowance without encoding one driver's constant. KMS does not care that the
buffer outlasts the framebuffer.

**Limits.** A contiguous allocation is linear, so a 90/270 rotation that needs a
tiled modifier cannot be served this way (the backend warns and the rotated
commit fails). The ring can grow to six full-screen buffers, so CMA capacity
bounds it; exhaustion surfaces as a named allocation failure, not a black
screen. `IVI_DRMVK_HEAP=<name>` pins a specific heap — a heap name, not a path
— and is not second-guessed if it cannot be opened.

A GPU without the modifier extension skips the export probe (it has nothing to
export) and logs instead:

```
[VulkanDrmBackend] the GPU has no DRM format modifiers; scanning out
                   linear images from the 'linux,cma' contiguous heap
```

On such a GPU a rotation that must be turned on the GPU is refused (turned
slots are allocated against modifiers), and platform views cannot import
dma-bufs (`[ihs_pv] dma-buf import unavailable`), so plugins fall back.

**What it is not.** It is not a fix for a display that refuses the *modifier*
(rk3588 below). That fails for a reason contiguity does not address, and still
refuses cleanly.

#### Board setup

- **Heap access.** The backend opens `/dev/dma_heap/<name>` as the user it runs
  as. Raspberry Pi OS creates the heaps `root:video 0660`, and its default user
  is in `video`; a stock Debian image such as the BeaglePlay's leaves the CMA
  heap `root:root 0600`, and the backend then refuses with "no contiguous
  dma-heap could be opened". To give it the Pi OS arrangement, add a udev rule
  in `/etc/udev/rules.d/60-dma-heap.rules` and put the user in `video`:

  ```
  SUBSYSTEM=="dma_heap", KERNEL=="linux,cma", GROUP="video", MODE="0660"
  ```

- **Heap size.** `grep -i cma /proc/meminfo` shows `CmaTotal` and `CmaFree`.
  The ring can hold six mode-sized buffers (about 35 MB at 1600×900, 50 MB at
  1920×1080), on top of what the display and other drivers already use. Raise
  it with `cma=` on the kernel command line, or on a Pi with the `cma-` option
  of the `vc4-kms-v3d` overlay.
- **Heap name.** `ls /dev/dma_heap` lists the heaps; `IVI_DRMVK_HEAP=<name>`
  pins one when the default pick is wrong.

### Vulkan version and virtualized GPUs

Independent of scanout, the device must expose **Vulkan 1.1** (the engine's
Skia backend requires it); stacks that expose only 1.0 are rejected at the gate.

A **virtualized GPU** is a subtler case: it can pass a read-only capability
check yet fail in the live backend. The confirmed example is the **Arduino
Uno Q**, whose Adreno 702 is presented through **virtio-gpu / gfxstream** (the
board runs Linux over a Qualcomm hypervisor). A read-only probe may enumerate a
capable Turnip device and pass the gate — but once the backend takes **DRM
master** and the guest tries to allocate GPU resources, virtgpu fails
(`DRM_IOCTL_VIRTGPU_… Bad file descriptor`, `Failed to create virtgpu
AddressSpaceStream`) and the Vulkan loader falls back to **llvmpipe** (software),
which the gate then rejects. The scanout side is otherwise fine — the `msm_dpu`
display has an SMMU and advertises `LINEAR` — but the virtualized render path
cannot produce a real scanout buffer under master. Lesson: the read-only gate
is necessary, not sufficient, on virtualized GPUs — the live master-holding run
is the decisive test.

## Rotation

`--drm-rotation <0|90|180|270>` rotates the scanout. The CRTC keeps its native
mode; for 90/270 the **render extent** (Flutter viewport + backing stores) is
swapped, and `drm_kms_vulkan_probe` / `--drm-list-modes` report which planes
can rotate.

A plane does the rotation where it can, and the GPU where it cannot (#848).
The backend decides before the first commit:

- **On a plane** when some plane on the CRTC that scans out the format lists
  the angle in its `rotation` property and, for 90/270, the driver can rotate a
  buffer layout the GPU exports. A tiled modifier the driver can rotate is used
  when the negotiated set has one; otherwise LINEAR, which most drivers rotate
  (vkms does, at any angle). amdgpu does not rotate LINEAR and never rotates
  DCC, so on amdgpu 90/270 needs a tiled non-DCC modifier. A plane can list
  the angle and still refuse it for the buffers the GPU exports, so the kernel
  is asked with a test-only commit before the first frame; nothing reaches the
  display. After the first rotated commit the backend checks the plane it was
  actually given, and logs an error once if the layer was composited or landed
  on a plane without the angle.
- **On the GPU** otherwise: a display with no `rotation` property at all
  (Renesas rcar-du on Sparrow Hawk), one that rotates only by 180 (vc4 on the
  Raspberry Pi), amdgpu with nothing rotatable, the LINEAR-only
  contiguous-heap scanout on a driver that does not rotate LINEAR, or a display
  that refuses the test commit (rockchip on the RK3588, whose planes rotate
  AFBC by 90/270 but not LINEAR). Each present
  draws the finished frame (overlays, platform views and the HUD already in it)
  turned into one of three panel-sized LINEAR scanout buffers, in the same
  submit as the scanout barrier, so the plane's in-fence covers it. The plane
  scans that out unrotated. The engine's buffers never reach a plane, so they
  are allocated against every modifier the GPU exports rather than the plane's
  set, which gives a sampleable tiled layout where the plane offers none.
  `IVI_DRMVK_GPU_ROTATION=1` takes this path even where a plane could rotate,
  for comparing the two. The cost is one full-panel draw per frame;
  `IVI_DRMVK_PLANE_LAYERS` is ignored while it is in use.

The startup log says which: `rotation rotate-90 on plane N` for a plane, and
`rotation 90 turned on the GPU: <why>` for the GPU.

`--drm-rotation` is applied by this backend and `wayland-leased-drm-vulkan`,
as above. drm-kms-egl and wayland-leased-drm-egl always turn the picture on the
GPU (see that backend's README). The software backends refuse it at startup.
The Wayland and headless backends ignore it with a warning: on Wayland the
compositor rotates the output (e.g. `weston.ini` `transform=rotate-90`).

### Input on a rotated display

Touch and the HW cursor track the rotation automatically: the touchscreen
position is scaled and inverse-rotated into the render viewport, and the cursor
sprite + position are rotated to match (amdgpu's cursor plane is rotate-0 only,
so the sprite is pre-rotated in software).

Relative pointers are **not** rotated by default — an external mouse is
user-relative, so its motion already matches the screen. A pointer bolted to a
rotated chassis (a built-in trackpad) can be corrected per device with a
repeatable flag, matched on the libinput device-name substring (first match
wins; unmatched devices pass through):

    --input-transform "<device-name-substring>=<0|90|180|270>[,flip-x][,flip-y]"

This is handled in the shared DRM seat, so it applies to both DRM backends.

**Steam Deck** (validated at `--drm-rotation 270`): touchscreen, HW cursor, and
the right trackpad all work. The right trackpad (a relative pointer) needs **no**
transform (`=0`) — its sensor is aligned to the landscape chassis. The left
trackpad is scroll / d-pad emulation in the controller's lizard mode (it folds
into the keyboard/scroll path, not a second pointer), so it is not separately
addressable through libinput; per-pad control would need the Steam Input /
hidraw protocol instead.

## Cross-compiling for the Raspberry Pi

emb cross-compiles the backend for aarch64 from the project's `.emb/`
(drm-kms-vulkan is the rpi5 backend set):

```sh
emb cross . --target rpi5-trixie --build --backend drm-kms-vulkan
```

It reuses the `drm-kms-egl` sysroot/toolchain (same DRM/GBM/seat deps; the
Vulkan entry points are dlopen'd, so no link-time `libvulkan`). A JIT (debug)
bundle works for testing: `flutter build bundle --debug` produces an
architecture-independent `kernel_blob.bin` that runs on the target's matching
debug engine.

---

## Diagnostics/Debug

- **Zero-copy gate.** The backend runs `ProbeDeviceCaps()` at `Create()`; on
  refusal it logs the cause and returns nullptr (FlutterView then exits with
  `EXIT_FAILURE`). To observe the gate without bringing up libseat / DRM master,
  run the standalone probe:

  ```sh
  drm_kms_vulkan_probe [/dev/dri/cardN]     # default /dev/dri/card0
  ```

  Exit code 0 = gate passed, 1 = refused. The probe also dumps every plane's
  advertised `IN_FORMATS` modifiers, decoded and labeled by plane type (PRIMARY
  / OVERLAY / CURSOR), so you can see whether the display can scan out a
  tiled/compressed layout (AMD DCC, ARM AFBC, Broadcom UIF) and on which plane.
  It is read-only (no DRM master), so it is safe to run alongside a live
  compositor. Force a refuse for testing with a software ICD:
  `VK_ICD_FILENAMES=<lavapipe icd.json> drm_kms_vulkan_probe`, or point it at a
  non-existent node.

- **Negotiated modifiers.** The backend logs the negotiated modifier set decoded
  by `DescribeModifier` (e.g. `AMD(GFX10_RBPLUS 64K_R_X dcc=1 retile)`).

- **`--drm-list-modes`.** Reports every connector's modes and which planes can
  rotate, then exits — no engine bring-up, no TTY required.

- **Cadence profiling.** `IVI_DRMVK_PROFILE` (or the `IVI_PROFILE` umbrella)
  enables per-frame cadence profiling, written from the rasterizer thread.

- **Validation layers.** Build with `-DBUILD_VULKAN_VALIDATION=ON` and run with
  `-d` to guarantee the Khronos validation layer even on images with no system
  layer registry.

- **Debug HUD.** With `-DBUILD_HUD=ON`, set `IVI_HUD` (or `[hud].enable`) to draw
  the imgui Vulkan HUD; it is recorded into the scanout-barrier command buffer
  (explicit-sync path only) so the scanout fence covers it.

---

## References

- [drm_kms_egl backend](../drm_kms_egl/README.md) — the shared session / modeset / seat / input stack and the GL present path.
- [shell/backend overview](../README.md) — the backend registry and `Backend` interface.
- [shell/display](../../display/README.md) — `DrmDisplay` and DRM mode-list support.
- [shell/input](../../input/README.md) — the shared `DrmSeat` (libinput + xkb, input transforms).
- [shell/backend/hud](../hud/README.md) — the debug HUD.
- [Vulkan `VK_EXT_image_drm_format_modifier`](https://registry.khronos.org/vulkan/specs/1.3-extensions/man/html/VK_EXT_image_drm_format_modifier.html) — the explicit-modifier image extension the zero-copy gate requires.
- [Linux DRM format modifiers](https://www.kernel.org/doc/html/latest/gpu/drm-kms.html) — KMS plane `IN_FORMATS` and framebuffer modifier import.
