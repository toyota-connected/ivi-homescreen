# drm_kms_egl backend

Direct DRM/KMS + GBM + EGL/GLES2 backend for ivi-homescreen. Runs the
Flutter shell on a bare Linux TTY without any compositor — the binary
talks to the kernel mode-setting driver directly via [drm-cxx][drm-cxx],
opens its DRM device through libseat (logind / seatd / built-in), and
schedules scanout either through the atomic plane allocator or a legacy
`drmModeSetCrtc` + page-flip fallback. EGL/GLES2 renders Flutter layers
into gbm_bo's that the kernel scans out directly.

This document is the architecture + operations guide for the backend.

---

## Architecture

```
                 ┌─────────────────────────────────────────┐
                 │             FlutterEngine               │
                 └──┬──────────────────┬──────────────────┬┘
                    │ rasterizer       │ platform         │ ui
                    ▼                  ▼                  ▼
  ┌─────────────────────────┐   ┌──────────────────┐
  │       DrmBackend        │   │  embedder API    │
  │  drm::Device  + GBM     │   └──────────────────┘
  │  EGL/GLES2 contexts     │
  │  DriverProbe::Resolved  │   ┌──────────────────────────────┐
  │  ┌─────────┐ ┌────────┐ │   │       DrmDisplay             │
  │  │ Drm     │ │ Drm    │ │   │  ┌────────────────────────┐  │
  │  │Compositor│ │Cursor │ │   │  │     DrmSession         │  │
  │  └────┬────┘ └────────┘ │   │  │ drm::session::Seat     │  │
  │       │                 │   │  │ HotplugMonitor (udev)  │  │
  │  ┌────▼─────┐           │   │  │ libseat dispatch loop  │  │
  │  │DrmCapture│  optional │   │  └───────────┬────────────┘  │
  │  │ SIGUSR1  │           │   │              │               │
  │  └──────────┘           │   │  ┌───────────▼────────────┐  │
  │                         │   │  │      DrmSeat           │  │
  │                         │   │  │ libinput + xkbcommon   │  │
  │                         │   │  │ KeyRepeater            │  │
  │                         │   │  │ optional DrmCursor*    │  │
  └─────────────────────────┘   │  └────────────────────────┘  │
              ▲                 └──────────────────────────────┘
              │  drm_dev_->fd()
              ▼
        /dev/dri/cardN (libseat-revocable fd)
```

### Module responsibilities

- **`DrmSession`** (`drm_session.{h,cc}`) — process-wide libseat session.
  Opens `/dev/dri/cardN` and `/dev/input/event*` through the seat
  provider so the fds are master-capable and revocable on VT switch.
  Owns the dispatch thread that pumps `Seat::dispatch()` and the udev
  `HotplugMonitor`. The dispatch loop blocks indefinitely on a
  `WakeEventFd` (reusing `shell/input/wake_event_fd.h`) rather than
  polling every 200 ms — both watched fds (libseat fd, hotplug fd) are
  readable only when there is something to dispatch, so the old timeout
  existed solely to re-evaluate the `stop_` flag, which changes exactly
  once at teardown. The eventfd is written once in the destructor after
  `stop_` is set, closing the lost-wake window across the check/block
  boundary. When the eventfd is unavailable (`fd() == -1`) the loop
  degrades to a 200 ms cap as fallback.
  Open() returns nullptr when no seat backend exists
  (no logind/seatd/builtin); callers fall back to a direct-open path
  with foreground-VT and `drmSetMaster` guards.

- **`DrmBackend`** (`drm_backend.{h,cc}`) — owns the DRM device, the
  GBM device + surface, the EGL display and contexts, the saved CRTC
  state for restoration on exit, and the compositor/cursor/capture
  objects. `Create()` runs in this order: `InitDrm` → `DriverProbe::
  Resolve` → `InitGbm` → `InitEgl` → instantiate `DrmCompositor`
  (when `BUILD_COMPOSITOR=ON`) → instantiate optional `DrmCursor` +
  `DrmCapture`.

- **`DrmCompositor`** (`drm_compositor.{h,cc}`, gated by
  `BUILD_COMPOSITOR=ON`) — Flutter compositor implementation. Two
  presentation paths:
  - **Plane allocator** (preferred): each Flutter layer gets its own
    overlay plane via `drm::planes::Allocator`. First atomic commit
    attaches `MODE_ID` / `ACTIVE` / connector `CRTC_ID` to bring the
    pipe up; subsequent commits are page-flips. On `vc4` and `msm_drm`, or
    anywhere with `--drm-explicit-sync yes`, the display waits for the GPU
    rather than the raster thread: each backing store carries an
    `EGL_ANDROID_native_fence_sync` fence to its plane's `IN_FENCE_FD`, so
    the next frame is built while the GPU still draws this one. On other
    drivers, which have not been checked, without the extension, or with
    `--drm-explicit-sync no`, the raster thread waits in `glFinish`. A
    frame of one backing store that differs from the last only in its buffer
    is committed without a `TEST_ONLY` commit first; if the kernel refuses
    it, that frame goes through GL and the next is tested. A platform view's displaced buffer is returned with the `OUT_FENCE_PTR` of the commit that displaced it (gated on
    `explicit_sync`, and only where the CRTC advertises the property).
    Implicit sync via dma-buf reservations still covers producers that
    hand back no acquire fence, and the GL-composite path releases on
    an eventfd rather than a fence.
  - **GL fallback** (`PresentViaGlFallback`): composes everything
    through a single GL framebuffer that `DrmBackend::Present` then
    drives via legacy `drmModeSetCrtc` + page-flip.
    Latches via `fallback_latched_` on a real allocator/commit
    failure; the next frame skips the plane path. EACCES (master
    loss during libseat pause race) is short-circuited and does
    NOT latch — see drm_compositor.cc's `errc::permission_denied`
    handling.

- **`DriverProbe::Resolved`** (`driver_probe.{h,cc}`) — runtime config.
  Every `kAuto` field in `DrmConfig` is resolved here against driver
  caps + plane introspection. Holds parsed EDID `ConnectorInfo`
  (monitor name + HDR static metadata) when the connector exposes one.
  `LogResolved` is the one-line startup summary visible in journal
  output.

- **`DrmCursor`** (`drm_cursor.{h,cc}`, gated by libxcursor →
  `HAVE_DRM_CURSOR`) — KMS hardware cursor on a CURSOR-type plane
  (or legacy `drmModeSetCursor` fallback). Loads the system "default"
  arrow at DPI-scaled size from the XDG icon theme. Pointer position
  is plumbed in from `DrmSeat::HandlePointerMotion` via an atomic
  pointer. The first atomic commit is deferred to the first pointer
  motion so it doesn't race the compositor's first-commit modeset.

- **`DrmCapture`** (`drm_capture.{h,cc}`, gated by blend2d →
  `HAVE_DRM_CAPTURE`) — SIGUSR1-driven CRTC snapshot diagnostic. See
  [Capturing a snapshot](#capturing-a-snapshot) below.

- **`DrmDisplay`** (`shell/display/drm_display.{h,cc}`) — non-backend
  container. Owns the `DrmSession` (so its lifetime spans backend
  re-creation) and `DrmSeat`. Exposes `SetCursor(DrmCursor*)` to wire
  the backend-owned cursor to the seat dispatch thread after backend
  creation.

- **`DrmSeat`** (`shell/input/drm_seat.{h,cc}`) — libinput-backed seat
  on its own dispatch thread. Translates evdev events to
  `FlutterPointerEvent` / `FlutterKeyEvent`, drives auto-repeat via
  `drm::input::KeyRepeater`, forwards pointer motion to the optional
  `DrmCursor`. Exposes a dormant `ReloadKeymap(KeymapConfig)` API
  for a future settings/locale channel — last-writer-wins via a
  thread-safe pending slot.

### Threading model

- **Main thread**: argv parse, Flutter engine bring-up, the run loop
  that pumps the engine.
- **Flutter rasterizer thread**: calls into `DrmBackend::Present` (GL
  fallback) or `DrmCompositor::PresentLayers` (plane path). All
  KMS commits originate here.
- **DrmSession dispatch thread**: services libseat events
  (pause/resume) and the udev `HotplugMonitor`. Long-running but
  mostly idle.
- **DrmSeat dispatch thread**: drives libinput on
  `seat_->poll_fd()`, drains the `KeyRepeater` timerfd, posts
  `FlutterPointerEvent` / `FlutterKeyEvent` onto the platform task
  runner.

Cursor commits (when the cursor is active) race the compositor's
commits at the libdrm boundary; the kernel serializes
`drmModeAtomicCommit` ioctls per fd. drm::cursor::Renderer is single-
thread-owned (the seat thread); the compositor never touches it.

---

## Features

| Capability | Status | Toggle / scope |
|---|---|---|
| Atomic plane allocator (overlay-per-layer) | ✓ | `BUILD_COMPOSITOR=ON` + driver supports atomic |
| Legacy `drmModeSetCrtc` + GL fallback | ✓ | Always (driver auto-detect + commit-failure latch) |
| Foreground-VT guard (no-libseat path) | ✓ | Refuses to run from a non-foreground VT |
| libseat session (logind/seatd/builtin) | ✓ | Auto-detected at startup |
| Connector ranking + `--drm-connector` pin | ✓ | Internal panels (eDP/LVDS/DSI/DPI) preferred |
| EDID + HDR static-metadata logging | ✓ | Logged at startup via libdisplay-info |
| Auto key-repeat | ✓ | `IVI_DRM_KEY_REPEAT=0` to disable |
| Dormant `ReloadKeymap` API | ✓ | No caller wired; intended for settings channel |
| KMS HW cursor (CURSOR plane or legacy) | ✓ | Requires libxcursor; `IVI_DRM_CURSOR=0` to disable |
| Connector hotplug observability | ✓ | Logs udev events; no auto-remodeset yet |
| SIGUSR1 CRTC PNG snapshot | ✓ | Requires Blend2D; `IVI_DRM_CAPTURE=1` to arm |
| EACCES (master loss) skip-frame | ✓ | Always; avoids latching GL fallback during libseat pause |
| HDR signaling (HDR_OUTPUT_METADATA) | deferred | Waiting on Flutter HDR API |
| Explicit sync (`IN_FENCE_FD` / `OUT_FENCE_PTR`) | plane path | Release fence published to platform views; GL-composite path still on the eventfd |
| Scanout rotation (0/90/180/270) | ✓ | `--drm-rotation`, turned on the GPU; any display, plane path off (see [Rotation](#rotation)) |

---

## Build steps

### Dependencies

Ubuntu 24.04 / Debian 13 / Fedora 41+:

```bash
sudo apt-get install -y \
  ninja-build cmake pkg-config meson \
  libwayland-dev wayland-protocols libxkbcommon-dev \
  libegl1-mesa-dev libgles2-mesa-dev mesa-common-dev \
  libdrm-dev libgbm-dev libinput-dev libudev-dev \
  libxcursor-dev \
  libseat-dev \
  libglib2.0-dev libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev
```

Optional (enables `drm::capture` / SIGUSR1 snapshot):

```bash
sudo apt-get install -y libblend2d-dev
```

> `libdisplay-info ≥ 0.2.0` is required by the EDID readout. Ubuntu
> 24.04 ships 0.1.1; the CI workflow at `.github/workflows/drm-kms.yml`
> auto-builds 0.2.0 from source via the
> `.github/actions/setup-libdisplay-info` composite action when the host
> is too old. Local devs on 24.04 need the same fallback or a backport.

### Configure + build

DRM-only build (the canonical configuration for this backend):

```bash
cmake -GNinja -B cmake-build-debug-clang \
  -DCMAKE_BUILD_TYPE=Debug \
  -DBUILD_BACKEND_DRM_KMS_EGL=ON \
  -DBUILD_BACKEND_WAYLAND_EGL=OFF \
  -DBUILD_BACKEND_WAYLAND_VULKAN=OFF \
  -DBUILD_COMPOSITOR=ON

ninja -C cmake-build-debug-clang
```

`BUILD_BACKEND_DRM_KMS_EGL` is mutually exclusive with the two Wayland
backends — disabling them is mandatory.

`BUILD_COMPOSITOR=ON` is recommended; it enables the atomic plane
allocator path. Without it, the build still works but only the legacy
GL fallback runs and `drm_compositor.cc` is excluded.

Output binary: `cmake-build-debug-clang/shell/homescreen` (the name is
`EXE_OUTPUT_NAME` from `cmake/options.cmake:204` — default "homescreen").

### Build matrix (compositor / scene)

Two CMake options select the present path. They are independent of the
runtime `--drm-compositor auto|planes|gl` flag (which only picks among
what was compiled in):

| Config | CMake flags | Present path compiled in |
|--------|-------------|--------------------------|
| **C1** | `-DBUILD_COMPOSITOR=OFF` | Legacy GL only — `eglSwapBuffers` + `drmModePageFlip`. `drm_compositor.cc` is excluded. |
| **C2** | `-DBUILD_COMPOSITOR=ON` | Full path: `LayerScene` direct-scanout when the primary supports `REFLECT_Y`, GL composite otherwise. **Recommended / canonical.** |

`BUILD_COMPOSITOR=ON` compiles `DrmCompositor` together with the drm-cxx
`LayerScene` present path; the GL composite runs as a runtime fallback
where no plane supports `REFLECT_Y` (or a frame overflows the backing
store / carries a platform view). The build matrix exercises both C1 and
C2 on x86_64 and aarch64.

The aarch64 cross-build maps these as: emb's `drm-kms-egl` backend → **C1**
(default direct DRM/KMS + GBM); adding `BUILD_COMPOSITOR=ON` to that
backend's `defines` → **C2**.

Per-driver note: on **rockchip** (rk3588 VOP2) the primary advertises
`REFLECT_Y` and passes a `TEST_ONLY` atomic commit with it, but a live
reflected scanout faults the display IOMMU; C2 therefore force-selects
the GL-composite sub-path on that driver (zero-copy direct-scanout is
not usable there). vc4 and amdgpu are unaffected.

On **vc4 with no IOMMU** (Raspberry Pi 4) the display reads only contiguous
memory. The kernel may still accept a GPU buffer, and then the display shows a
copy made at that moment: the view's picture stops and jumps between old
frames (#954). A platform view goes to a plane there only when its buffers come
from a CMA heap or a V4L2 device, as a video decoder's do, and is composited
otherwise. The log says so once.

### Optional features detected at configure time

- **libxcursor** missing → `HAVE_DRM_CURSOR` undefined, `drm_cursor.cc`
  not compiled, no HW cursor available at runtime
- **blend2d** missing → `HAVE_DRM_CAPTURE` undefined, `drm_capture.cc`
  not compiled, SIGUSR1 snapshot becomes a no-op

libxcursor and blend2d are configure-time soft probes; missing either is
logged at `message(STATUS …)` and the build continues.

**libseat is not.** It defaults to a hard requirement, so a sysroot without
`libseat-dev` fails the configure rather than shipping a build that has
quietly lost VT-switch support. Override it explicitly:

| `-D DRM_CXX_SESSION=` | configure | `libseat.so.1` in `DT_NEEDED` | runtime |
| --- | --- | --- | --- |
| *unset* (default) or `ON` | fails without `libseat-dev` | yes | seat session when one is reachable, else direct open |
| `AUTO` | soft probe | if found | seat session when found and reachable, else direct open |
| `OFF` | no probe | no | direct open only |

`OFF` is for an image with no `libseat.so.1` — a kiosk that owns the display
outright, which is what `--drm-no-seat` already does at runtime. It needs no
source change: drm-cxx compiles a stub whose `Seat::open()` returns `nullopt`,
and `DrmSession::Open()` already turns that into the direct-open fallback.

> The build needs `libseat-dev` in the sysroot; the binary needs
> `libseat.so.1` in the **target image**. Nothing at configure time can check
> the latter, so a cross build for an image without it fails in the loader
> after deploy. The configure prints a reminder whenever libseat is linked.

---

## Running

The shell needs a Flutter app bundle. Canonical bundle for smoke
testing (per the project's memory notes): `tcna-packages/
video_player_linux/example/player/.desktop-homescreen/`.

On an integrated system, also give the shell the scheduling policy of the
compositor it displaces — see
[docs/drm-kms-scheduling.md](../../../docs/drm-kms-scheduling.md).

```bash
# Switch to a bare TTY (Ctrl+Alt+F3 or similar) so something else
# isn't holding DRM master; or run via systemd with seatd/logind.
./cmake-build-debug-clang/shell/homescreen \
  -b /path/to/.desktop-homescreen/ \
  --drm-device=/dev/dri/card1
```

Typical first-run log lines worth reading:

```
[DrmSession] libseat session via logind acquired
[DrmBackend] opened /dev/dri/card1 via libseat (fd=N)
[DrmBackend] picked connector eDP-1 via rank
[DrmBackend] connector=N crtc=M mode=1920x1080@60Hz
[DrmBackend] driver='amdgpu' compositor=planes modeset=atomic
              primary-fmt=XR24 bs-fmt=AR24 overlay-planes=yes ...
[DrmBackend] panel='Samsung TBD' hdr=type1:y sdr:y hdr:y pq:y hlg:n
              lum-max=1000 lum-min=0.0050
[DrmCursor] ready (sprite=24px buffer=64px path=atomic-cursor plane_id=N)
```

### Useful CLI flags

| Flag | What it does |
|------|-------------|
| `-b <path>` | Path to the Flutter app bundle (required) |
| `--drm-device=<path>` | Override `/dev/dri/card1` |
| `--drm-connector=<name>` | Pin a specific connector (e.g. `eDP-1`, `HDMI-A-1`) |
| `--drm-list-modes[=<dev>]` | Print every connector + its modes, then exit |
| `--drm-mode=<W>x<H>@<R>` | Pin a specific mode (e.g. `1920x1080@120`); default = preferred mode |
| `--drm-compositor=auto\|planes\|gl\|root` | Force compositor strategy; `root` redraws only what changed, see [Partial repaint](#partial-repaint) |
| `--drm-modeset=auto\|legacy\|atomic` | Force modeset API |
| `--drm-allow-nonblock-modeset=auto\|yes\|no` | Override `NONBLOCK \| ALLOW_MODESET` quirk |
| `--drm-primary-format=auto\|xrgb8888\|xbgr8888\|argb8888\|abgr8888\|rgb565` | Force primary plane format |
| `--drm-overlay-planes=auto\|yes\|no` | Disable overlay-plane scanout |
| `--drm-explicit-sync=auto\|yes\|no` | Fences in place of waits. `auto`: platform views where the primary plane has `IN_FENCE_FD`, Flutter's own frames only on drivers known to honor it (`vc4`, `msm_drm`); `yes`: both; `no`: neither. The startup log shows both as `explicit-sync` and `scene-fence` |
| `--drm-async-flip=auto\|yes\|no` | DRM_MODE_PAGE_FLIP_ASYNC for tearing updates |
| `--drm-pipeline-depth=1\|2` | Frames in flight; `2` gives the raster thread a frame of headroom. Only applies when the legacy present path drives scanout — see [Choosing a pipeline depth](#choosing-a-pipeline-depth) |
| `--drm-rotation=0\|90\|180\|270` | Rotate the display counter-clockwise; see [Rotation](#rotation) |
| `-f` / `--fullscreen` | Drive panel at preferred mode (clears explicit w/h) |
| `--debug-backend` | Verbose per-frame plane assignment log |

Every `--drm-*` flag has a `HOMESCREEN_DRM_*` env-var equivalent and a
`view.drm_*` TOML key. CLI > env > TOML.

### Partial repaint

With a compositor, which platform views need, Flutter redraws the whole view for
every frame. `--drm-compositor=root` gives it one surface instead. It then
redraws only what changed since the buffer it draws into was last used, and the
backend shows that buffer as before: on a plane where `auto` would, with the
same fences and pacing.

Use it for an app without platform views whose picture mostly stands still.
On a Raspberry Pi 4, a 1280x1440 page of cards with one spinner took 12 % less
CPU time with it; a picture that changes all over gains nothing.
Platform views are not shown. Textures (video, camera) are drawn as usual. It
needs Skia and a single output; under Impeller or with added outputs the log
says so and `auto` is used.

### Frame pacing

`--drm-pipeline-depth` decides whether the raster thread waits for the page
flip — on the legacy present path. It has no effect while the plane compositor
is driving scanout; see [Choosing a pipeline depth](#choosing-a-pipeline-depth)
for when that is and how to tell.

At depth **1** (the default) `Present()` calls `WaitForPendingFlip()` before it
swaps, so the raster thread sits idle for whatever is left of the current
scanout. That is the lowest-latency arrangement and it is why it remains the
default, but it leaves the frame no headroom. A present-phase breakdown on a
1280x720@60 panel:

```
present: wait_flip=14025us swap=819us lock+commit=152us total=14996us
present: wait_flip=12924us swap=816us lock+commit=150us total=13890us
```

The wait is ~93% of `Present()`; the real GPU work is the ~0.9 ms swap. Work
that runs a millisecond long therefore misses the vsync and the flip repeats
the previous frame.

At depth **2** the finished frame is queued instead, and the flip-complete
handler commits it at the earliest moment KMS will take one. The engine already
hands the backend frame N+1 while flip N is in flight — `drm_kms_vulkan` relies
on the same thing for its slot ring — so this is the EGL path catching up. KMS
still accepts one flip per CRTC; what changes is that the raster thread stops
waiting for it.

Measured with `test/integration/scroll_bench`, same panel:

| | dropped frames | raster p50 | raster p99 |
|---|---|---|---|
| depth 1 | 7.34% | 16.37 ms | 19.74 ms |
| depth 2 | 0.11% | 2.41 ms | 6.03 ms |

Note what `raster p50` does: 16.37 ms is the refresh period, not GPU time. The
real cost was 2.41 ms all along.

Two things to know before turning it on:

- It costs up to one frame of latency. Leave it at 1 where
  input-to-photon matters more than smoothness.
- It holds three buffers at once — scanning, flip-pending, and queued. A
  shallow `gbm` pool can leave the swap with nothing to return; the backend
  waits out the pending flip and retries once, degrading to depth-1 behavior
  for that frame rather than failing the present.

#### Repaint window

On top of the flip wait, every present path waits until a margin before the
next vblank, counted from the last flip. Only then does it latch platform
views' newest buffers and commit (or, on the GL fallback, composite and swap).
The flip lands on the same vblank either way. A producer buffer submitted just
after the flip makes that vblank instead of the next.

Only a frame with a platform view in it waits (#980). Nothing else in a frame
is latched late, and the wait is on Flutter's raster thread, which cannot
start its next frame meanwhile: with an external texture and Flutter drawing
every refresh, waiting cost about 9 frames a second. The startup log names the
window (`repaint window 5000 us, widened after a missed vblank, ...`), and each
widening and the return to the base are logged.

The GL fallback waits only at depth 1; at depth 2 its frame queues behind the
flip as described above. `IVI_DRM_REPAINT_WINDOW_US` sets the margin (default
5000; `0` turns it off).

The window adapts. A commit whose flip misses the vblank it was meant for (the
composite, or a fence it waits on, needed more of the refresh) widens the window
by 1 ms, up to three quarters of a refresh. Only presents that arrived before
their window opened are judged: one that arrives later commits at once, and a
wider window would not have helped it. Flips on time ease it back toward its base over
a few seconds. The base is `IVI_DRM_REPAINT_WINDOW_US`, and
`IVI_DRM_REPAINT_WINDOW_ADAPT=0` keeps the window fixed at it. Producers read
the current window as `IhsPvCapabilities::latch_lead_ns`.

With `IVI_DRM_PROFILE`, `wait` covers the flip and the
window together. Vsync requests are also paced to at most one per refresh; see
[`shell/vsync`](../../vsync/README.md#pacing-to-the-vblank).

### Choosing a pipeline depth

**First: the flag only applies when the legacy present path is driving
scanout.** `--drm-pipeline-depth` is read in exactly one place,
`DrmBackend::Present()`, and that function runs only when the plane compositor
is not active. In a `BUILD_COMPOSITOR=ON` build — which is every shipping one —
`DrmCompositor` commits atomically through its own flip wait and has no depth
concept, so the flag changes nothing and `IVI_DRM_PRESENT_TRACE` prints
nothing. An empty trace means the plane path is in use, not that the
diagnostic is broken. Setup says so once when you ask for depth 2 anyway:

```
[DrmCompositor] --drm-pipeline-depth=2 does not apply while the plane path
owns scanout; it takes effect only if the plane path falls back to GL composite
```

The depth is live in two cases: a `BUILD_COMPOSITOR=OFF` build, and a
compositor build whose plane path has fallen back to GL composite. Neither
`--drm-overlay-planes no` nor `IVI_DRM_NO_DIRECT_SCANOUT=1` moves present off
the scene — both still construct it.

The rest of this section assumes one of those two cases.

The flag takes 1 or 2; anything else is clamped. The decision is not a guess —
`IVI_DRM_PRESENT_TRACE=1` logs the split every 60th frame, and the split is the
answer:

```
# depth 1
present(flipped): wait_flip=13978us swap=832us rest=185us total=14995us
# depth 2, same binary, same panel
present(queued):  wait_flip=1us     swap=742us rest=39us  total=782us
```

`wait_flip` is time the raster thread spent blocked on the previous page flip.
`swap` plus `rest` is the work — `eglSwapBuffers`, the buffer lock, the FB
import and the commit.

**Raise to 2 when `wait_flip` dominates and frames still repeat.** The first
half of that is the flag's own trace; the second half is what makes it a
problem rather than a curiosity, because a shell can block for most of a
period and still never miss one.

The symptom that sends you here is visible judder while everything reports
healthy:

```
[DrmVsync] profile (n=60): fps=58.98 ... stalls=0 buckets[60Hz/...]=60/0/0/0/0
```

That line counts flips, not distinct frames. A repeated frame flips exactly on
schedule, so a shell dropping 7% of its frames still reports a clean 60/60
here. To confirm content cadence, build the app with `TIMINGS_FILE` (see the
`scroll_bench` README) and look at the gaps between successive `vsyncStart`
values: anything near two refresh periods is a repeated frame.

**Stay at 1 when the work already fits, or when latency is the point.** Read
`swap + rest` at depth 2 — that is the real per-frame cost with no wait mixed
in. If its p99 sits well inside the refresh period, depth 1 has enough slack
and costs you nothing; measured here it was ~0.8 ms against 16.67 ms. Depth 2
adds latency, so a view whose job is tracking touch or displaying a camera
wants depth 1 even when it could afford 2.

What that latency costs is measurable. On a workload that drops no frames at
either depth, 1280x720@60 under a synthetic 125 Hz drag, two runs per arm:

| | motion-to-photon p50 | p95 | p99 | fps | dropped |
|---|---|---|---|---|---|
| depth 1 | 23.5 ms | 31.5 | 32.5 | 60.0 | 0 |
| depth 2 | 24.5 ms | 32.5 | 33.5 | 60.0 | 0 |

About +1 ms across the distribution, not the full frame the upper bound
suggests — depth 2 queues only when a flip is already pending, so it adds a
frame opportunistically rather than unconditionally. The point stands either
way: when nothing is dropping, depth 2 is a latency tax with no upside. It
pays where depth 1 actually drops frames, which is the 7.34% -> 0.11% case
above.

**Depth 2 is the ceiling, and not always reachable.** KMS takes one flip per
CRTC, so a third queued frame has nowhere to go; the depth is capped at 2 by
design rather than by the enum. Depth 2 also holds three buffers at once
(scanning, flip-pending, queued), and the `gbm` pool size is the driver's
choice. On a pool of two, the swap finds nothing free, the backend waits out
the flip and retries, and you land back at depth-1 timing — so verify with the
trace that `wait_flip` actually fell, rather than assuming the flag took.

**Where it applies.** Only this backend reads the depth.  drm-kms-vulkan, the
Wayland backends, headless and software ignore it.  Within drm-kms-egl it
doesn't depend on the GPU or driver: it applies wherever the legacy present
path runs, as described above.  In a compositor build that is the GL fallback,
which is common in practice: a platform view under a rounded clip, or any
`--drm-rotation`, sends every frame through it.

Before #913 was fixed, depth 2 was also the workaround for a session on a
Raspberry Pi 5 (vc4) that settled at 30 fps after a GPU overload.  The flip
handler removed the outgoing framebuffer, which could wait out a vblank, and
depth 1 waits on the handler.  Framebuffers are now kept per buffer, and depth
1 recovers on its own.

**Testing a depth.** Run the same app at each depth with the trace on, and
compare the trace and the per-second `FPS:` line, which `-d` turns on:

```bash
IVI_DRM_PRESENT_TRACE=1 homescreen -b <bundle> -d --backend drm-kms-egl \
  --drm-pipeline-depth=1
IVI_DRM_PRESENT_TRACE=1 homescreen -b <bundle> -d --backend drm-kms-egl \
  --drm-pipeline-depth=2
```

or in `config.toml`:

```toml
[view.backend.drm]
pipeline_depth = 2
```

At depth 2 the trace shows `present(queued)` with `wait_flip` near zero.  If it
prints nothing, the plane path owns scanout and the depth isn't in effect;
setup logs the `does not apply while the plane path owns scanout` line above.
If it still shows `present(flipped)` with a large `wait_flip`, the gbm pool is
too small to hold a queued frame.

Pacing and scheduling are separate problems and both have to be right — see
[docs/drm-kms-scheduling.md](../../../docs/drm-kms-scheduling.md).

### Rotation

`--drm-rotation <0|90|180|270>` turns the display counter-clockwise, the same
way a plane's `rotation` property would, so a config means the same thing here
and on drm-kms-vulkan. This backend never asks a plane to rotate: the picture
is turned on the GPU, so it works on a display whose planes have no `rotation`
property at all (Renesas rcar-du on Sparrow Hawk, for one). drm-kms-vulkan uses
a plane where one can rotate and turns on the GPU where none can.

- **Extent.** The CRTC keeps its mode and the scanout surface is the whole
  mode. Flutter renders at the turned extent: 90/270 swap the mode's width and
  height. A configured `width`/`height` is the size Flutter renders at, clamped
  to the turned mode and centered once turned.
- **How, with `BUILD_COMPOSITOR`.** Every frame takes the GL composite
  (`PresentViaGlFallback`), which draws each layer turned onto the panel. The
  plane path and direct scanout of backing stores stay off for the session,
  since a plane would show a backing store unturned. That is one full-screen
  draw per frame more than direct scanout costs, and the same as
  `--drm-compositor gl`.
- **How, without it.** Under Skia, with no `width`/`height` configured, the
  engine turns the picture itself through the embedder's
  `surface_transformation`, at no extra cost. Impeller ignores that hook, and
  it cannot center a smaller picture, so otherwise the engine renders upright
  into an offscreen framebuffer and the present draws it turned onto the panel
  (`GlTurn`): one full-screen draw per frame. The startup log names the one
  in use: `rotation N: the engine turns the picture`, or `rotation N: turned
  at present`.
- **Input.** The shared DRM seat turns touch and the HW cursor exactly as for
  drm-kms-vulkan (see that README's "Input on a rotated display"). The
  GL-composited cursor and the debug HUD are turned with the picture.
- **Additional outputs.** `--drm-rotation` turns the first `[[view.output]]`.
  Each additional one is turned by its own `rotation` key (0/90/180/270,
  default 0), independently of the first, and its view is laid out at its
  mode turned. Whenever an additional output's frame takes the GL composite
  -- always, when it is rotated -- the frame is drawn into scanout buffers of
  that output's own and committed on its CRTC's primary plane. A VT switch
  pauses and re-modesets every output, and when an additional output's
  connector is reconfigured (or comes back) at a different preferred mode, it
  is driven at that mode from its next frame and its view is resized to it.
  Its `mode` key (`<W>x<H>@<R>`, as `--drm-mode` is for the first) drives it at
  that mode instead of the preferred one, for as long as the display connected
  offers it.
  Pointer and touch input reach its view, and it shows the cursor while the
  pointer is on it (see
  [Multiple displays](../../configuration/README.md#multiple-displays)):
  on its CRTC's cursor plane where the legacy cursor ioctls can drive that,
  otherwise -- always, when it is rotated -- drawn into its frames, which are
  then GL composited. A press or touch on its view gives that view focus
  (`FlutterEngineSendViewFocusEvent`). With the debug HUD on it has a HUD of
  its own, and every output's frames are GL composited, the first's included:
  a frame scanned out as it is has nowhere to draw it. Platform views are registered
  with every output's compositor, so one is drawn in whichever view's frame holds it, and its
  frames are reported presented at that output's flip (#965, ABI 1.29). Each
  additional output's flips are its view's clock for
  `ihs_pv_flutter_view_frame_clock` (#966, ABI 1.30); view 0's output drives
  the engine.
- **An output on another card** names it with `device` (#1004). That card is
  taken through the seat session (or opened, with master, when there is no
  seat), probed as the first card is, and read for its own flips. Frames are
  still drawn on the first card's GPU: an output on the other card allocates
  its buffers LINEAR and imports them there as dma-bufs, so that card has to
  take a LINEAR buffer from the GPU. A VT switch resumes each card's outputs
  with that card, and its connector changes are followed as the first card's
  are. On a lease the outputs are the lease's, all on one card, and `device`
  is refused.
  When the last of its outputs is unplugged the card is given up, so another
  process can drive it: the flip reader stops, the buffers and framebuffers
  go, and the card is closed, through the seat session when there is one. A
  suspended view goes on drawing, into buffers no card shows. The first output
  to come back takes the card again and is set up as at startup. If the card
  cannot be had then, that is logged and tried again at the next connector
  event, or when the session is switched back to. The first card is kept.

```toml
[[view.output]]
name = "HDMI-A-1"   # turned by --drm-rotation / backend.drm.rotation

[[view.output]]
name = "HDMI-A-2"
rotation = 90

[[view.output]]
name = "DSI-2"
device = "/dev/dri/card1"   # another card
```

### Anti-aliasing (MSAA)

Impeller's OpenGL ES backend anti-aliases geometry only through MSAA, and it
renders into the framebuffer of a backing store the embedder hands it as is.
With a single-sample store, every border, rounded rect, circle and path
Flutter draws reaches the panel with no anti-aliasing. So, when
`msaa_samples` is set, the compositor gives each Flutter backing store a
multisampled color buffer and a multisampled D24S8 buffer, and resolves it with
`glBlitFramebuffer` into the scanout buffer at the top of every present. The
resolve keeps the store's own color format and does not flip, so it stays on
the GPU. Where the driver refuses to resolve into a scanout buffer,
`GL_EXT_multisampled_render_to_texture` is used instead: Flutter draws into the
scanout buffer itself, with no multisampled color buffer and no blit, and the
log says
`MSAA drawn straight into the scanout buffer`.

It is off unless `[global] msaa_samples` / `--msaa-samples` is set, whatever
`BUILD_EGL_ENABLE_MULTISAMPLE` says, because the cost below grows with every
platform view. Set it to 4 for anti-aliased edges under Impeller; it is clamped
to `GL_MAX_SAMPLES`, and `0` renders single-sample. Skia always renders
single-sample (it anti-aliases on its own). The startup log says which:
`backing-store MSAA: 4x`, or `backing-store MSAA: off (<reason>)`. Under
Impeller with the key unset, the reason is
`not set; Impeller will not anti-alias, see --msaa-samples`. It needs a
`BUILD_COMPOSITOR` build: without the compositor there are no backing stores,
and the backend ignores `msaa_samples`, with a warning.

The cost is per backing store, not per output. Flutter creates a full-size
store for the root layer and one more for each overlay above a platform view,
and each of them gets its own buffers and its own full-size resolve every
frame. At 4x a store needs:

| Store size | Multisampled color + D24S8 | Net of the dropped D24S8 |
|---|---|---|
| 1920x1080 | 66 MB | 58 MB |
| 1280x720 | 30 MB | 26 MB |
| 1024x600 | 20 MB | 17 MB |

So a 1080p screen with three platform views (four stores) adds about 230 MB.
On a Pi 5 with one store per output, GPU time per render job rose from about
0.8 ms to about 2.8 ms while the app animated, at the same frame rate; each
overlay store adds its own multisampled rendering and resolve on top. A store
the last frame did not use (an overlay whose platform view went away) frees
its MSAA buffers at the next present, and gets them back if it is reused.

### Env vars for runtime toggles

| Env | Default | Effect |
|------|---------|--------|
| `IVI_DRM_HOTPLUG` | (on) | `0` disables the udev hotplug monitor |
| `IVI_DRM_KEY_REPEAT` | (on) | `0` disables auto-repeat for held keys |
| `IVI_DRM_CURSOR` | (on) | `0` disables the KMS HW cursor |
| `IVI_DRM_CURSOR_PLANE` | (unset) | A plane id: the HW cursor goes on that plane (an overlay, to run the overlay path where there is a cursor plane) |
| `IVI_DRM_CAPTURE` | (off) | `1` arms the SIGUSR1 snapshot handler |
| `IVI_DRM_VSYNC` | (on) | `0` falls back from Flutter `vsync_callback` (PAGE_FLIP_EVENT-locked) to the engine's internal wall-clock scheduler |
| `IVI_VSYNC_PACE` | (on) | `0` answers every vsync request at once rather than at most one per refresh |
| `IVI_DRM_REPAINT_WINDOW_US` | `5000` | How far before the vblank a present latches and commits, in microseconds (the floor when it adapts); `0` commits as soon as Flutter presents. See [Repaint window](#repaint-window) |
| `IVI_DRM_REPAINT_WINDOW_ADAPT` | (on) | `0` keeps the repaint window fixed instead of widening it after a missed vblank |
| `IVI_DRM_RT` | (off) | Set to anything non-empty to enable per-thread priority elevation via Flutter's `thread_priority_setter` — rasterizer gets `SCHED_FIFO` prio 2, UI thread `SCHED_FIFO` prio 1, background tasks `SCHED_BATCH`. The deliberately low prios let amdgpu / ksoftirqd kthreads preempt the rasterizer during `glFinish` (bumping to prio 10 regressed cadence from 98% → 41% on this hardware). The platform task runner thread (asio flip monitor) is covered too. DrmSession / DrmSeat stay at default. |
| `IVI_DRM_RASTER_DRAIN` | (on) | `0` stops the rasterizer draining its own `PAGE_FLIP_EVENT` in `WaitForPendingFlip`; it then waits on the flag in slices and the card's reader thread delivers the completion. The drain exists because that reader is unprioritized and can be CPU-starved under heavy raster load, leaving `flip_pending_` set so the next `drmModePageFlip` returns `EBUSY`. Turning it off also makes `stage_cursor=auto` revert to staging on nvidia-drm. |
| `IVI_DRM_PRESENT_TRACE` | unset | Log the present-phase split (`wait_flip` / `swap` / `rest`) every 60th frame; how you size `--drm-pipeline-depth`. Prints nothing while the plane compositor drives scanout, because the traced path does not run |
| `IVI_DRM_FRAME_QUEUE` | (auto) | The frame queue lets Flutter go on to the next frame while a finished one waits for the flip ahead of it. It can give many more frames per second or none, and up to about one frame more delay from input to screen, depending on the device and the scene. So where frames miss the display's rate it is tried for about a second, and kept if frames came at least 7 % faster than without it both before and after; a scene that keeps up is never queued. `1` queues whenever a frame can be, `0` never does. In use it takes a fourth buffer per backing store, freed when the queue is found to be no help. Where drawing a frame takes the CPU longer than a refresh, Flutter also starts its next frame as soon as it has room for one, not on the next vblank. Only for frames of Flutter's own content alone, on the output that paces Flutter unless `1` is set, and only where the plane path fences its frames (`scene-fence=yes` in the startup log) |
| `IVI_DRM_FLIP_TRACE` | (off) | `1` logs every PAGE_FLIP_EVENT (frame-cadence diagnostic) |
| `IVI_DRM_PROFILE` | (off) | Anything non-empty enables per-frame composite profiling. Every 60 frames, `PresentFramed` / `PresentLayers` log a line: `framed/planes profile (n=60): wait=Xms compose=Yms commit=Zms total=Wms` with both per-stage mean and max. Useful for diagnosing where the per-frame budget goes. |
| `IVI_DRM_NO_DIRECT_SCANOUT` | (off) | `1` forces GL composite even when REFLECT_Y is available. Diagnostic — bisects visual artifacts that may live on the direct-scanout path. |
| `VIDEO_PLAYER_AUDIO_SINK` | — | Set to `alsasink` on bare TTY (no PipeWire) |

#### Real-time scheduling: capability setup

For how this compares with scheduling the shell from its systemd unit — and which to choose — see
[docs/drm-kms-scheduling.md](../../../docs/drm-kms-scheduling.md).

`IVI_DRM_RT` calls `pthread_setschedparam(SCHED_FIFO, ...)` on the rasterizer + UI threads (from inside Flutter's `thread_priority_setter` callback). The kernel rejects this with `EPERM` unless the process holds `CAP_SYS_NICE` (or runs as root). For an unprivileged install, grant the capability once on the binary:

```bash
sudo setcap cap_sys_nice=eip cmake-build-debug-clang/shell/homescreen
```

Then any user can run it with `IVI_DRM_RT=1`. Without the capability the `pthread_setschedparam` call silently returns `EPERM` and the thread stays at `SCHED_OTHER` — no warning, no partial fallback. If your `IVI_DRM_RT` flag isn't visibly helping, check that `getcap <binary>` reports `cap_sys_nice=eip`.

Default off because a `SCHED_FIFO` thread that spins (infinite loop, deadlock) is unrecoverable without a hard reset — that's painful during compositor development. Once the code earns trust the default should flip on.

On an idle system the boost is small (~+10pp of frames hitting the vblank deadline in local benchmarks at 60 Hz). It pays off proportionally more at higher refresh rates (240 Hz has a 4.2 ms vblank budget — much tighter) and on systems with competing CPU load.

---

## Capturing a snapshot

The SIGUSR1 snapshot diagnostic dumps the current per-plane composition
of the active CRTC to a PNG. Use it for "why did the screen render
wrong" tickets — captures actual scanout pixels, not just commit state.
With additional outputs (`[[view.output]]`), the same signal writes one
PNG per output: the primary's as `<app>-snapshot-<ms>.png`, view N's as
`<app>-snapshot-<ms>-view<N>.png`.

### Prerequisites

- Build configured with Blend2D present (`message(STATUS) blend2d
  found` at cmake time, or check the link line for `libblend2d.so`).
- `IVI_DRM_CAPTURE=1` in the binary's environment at startup.

### Procedure

Start the binary with the env var set:

```bash
IVI_DRM_CAPTURE=1 ./cmake-build-debug-clang/shell/homescreen \
  -b /path/to/bundle/ &
```

You'll see this in the log on a successful arm:

```
[DrmCapture] SIGUSR1 capture armed; kill -USR1 12345 drops <dir>/homescreen-snapshot-<ms>.png
```

From a second terminal (or SSH), trigger a capture:

```bash
# By PID (the startup log printed it; or use pgrep)
kill -USR1 $(pgrep -x homescreen)

# Or by name directly
pkill -USR1 -x homescreen
```

Each signal produces one PNG. The frame on which the signal is
observed stutters by tens of milliseconds (DMA-BUF readback + PNG
encode); the next frame returns to normal.

### Output location

- **Preferred**: `$XDG_RUNTIME_DIR/homescreen/homescreen-snapshot-<unix-ms>.png`
  (mode-0700 per-user dir owned by systemd-logind).
- **Fallback** (no `XDG_RUNTIME_DIR`): `/tmp/homescreen-snapshot-<unix-ms>.png`,
  with `lstat()`-refusal if the file already exists (symlink-trap
  protection — a same-UID attacker can't pre-plant a symlink to
  redirect the write).

The directory + filename prefix come from CMake's `EXE_OUTPUT_NAME` via
`kApplicationName` in `config/common.h`; a rebadged build picks up its
own name.

### Limitations

- Tiled / AFBC / DCC / compressed modifiers are skipped with a warning
  (V1 of drm-cxx's snapshot).
- YUV-format planes (typical video overlays) are skipped with a warning
  — covering them needs GPU-assisted readback.
- Each capture is bounded by free space in the output dir.

---

## Diagnostics

### `--drm-list-modes`

Lists every connector and its modes without bringing up the engine.
Run from anywhere, no TTY required:

```bash
./homescreen --drm-list-modes=/dev/dri/card1
```

### `--debug-backend`

Per-frame plane assignment log (one line per layer):

```
[DrmCompositor] 3 of 5 layers on HW planes
[DrmCompositor]   layer 0 → plane 42 (fb_id=N, 1920x1080, zpos=0)
[DrmCompositor]   layer 1 → plane 43 (fb_id=N, 256x256, zpos=1)
[DrmCompositor]   layer 2 → composition (overflow)
[DrmCompositor]   comp_layer → plane 44 (fb_id=N)
```

### Hotplug events

Connector plug/unplug is logged at info level. The handler is
observability-only today — there is no auto-remodeset on disconnect.

```
[DrmBackend] hotplug: devnode=/dev/dri/card1 connector_id=N (active connector)
```

### Recovery from a SIGKILL'd bare-TTY run

The SIGKILL reverse-watchdog was removed in commit `2ab5004a` — when
libseat is active, seatd/logind cleans up the session on socket drop.
On the no-libseat path, a SIGKILL'd shell may leave the VT in K_OFF
(keystrokes don't echo) and the CRTC scanning out a freed BO. Recover
with:

```bash
sudo kbd_mode -a       # restore default kb mode on current VT
sudo chvt 7 && sudo chvt 1   # round-trip to force the kernel to reprogram CRTC
```

`stty sane` is insufficient — it touches the line discipline only, not
`KDSKBMODE`.

### Refused on a non-foreground VT (no-libseat path)

```
[DrmBackend] controlling terminal is not a kernel VT (major=136, minor=N) —
    you're running from a terminal emulator or SSH. Active VT is ttyN.
    Switch to ttyN (Ctrl+Alt+FN) and rerun ...
```

This guard exists because `drmSetMaster` can succeed from a non-
foreground VT but scanout still goes to whoever owns the foreground —
atomic commits silently accept, no PAGE_FLIP_EVENT fires, the shell
hangs waiting for the next flip. Fail-fast is better.

---

## Benchmarks

Measured on amdgpu (RDNA/Polaris-class), `feat/drm-kms-egl @ 85a78d10`, Fedora 43 kernel 6.19, running the flutter-wonderous-app bundle.

### Methodology

`IVI_DRM_FLIP_TRACE=1` logs every PAGE_FLIP_EVENT. The intervals between consecutive flips give the achieved cadence — that's the metric here. Each log is parsed with an awk one-liner that buckets intervals into native vblank multiples (e.g. at 240 Hz: ≤6 ms = 240 Hz hit, 7–11 ms = 120 Hz miss, 12–19 ms = 60 Hz miss). The reproducer scripts live in `/tmp/run-rt-test*.sh` in dev environments.

For a per-stage breakdown, `IVI_DRM_PROFILE=1` adds a log line every 60 frames with mean+max of `wait`/`compose`/`commit`/`total` from `PresentFramed` (framed mode) or `PresentLayers` (plane allocator) — see the env table above.

### Headline result

**240 Hz panel (2560×1440), wonderous fullscreen, `IVI_DRM_RT=1` + `IVI_DRM_VSYNC=1`:**

| Cadence bucket | Frames | % |
|---|---:|---:|
| 240 Hz native (≤6 ms) | 63 479 | **98.0%** |
| 120 Hz (7–11 ms) | 1 141 | 1.8% |
| 60 Hz (12–19 ms) | 134 | 0.2% |
| 30 Hz (20–36 ms) | 5 | ~0% |
| Idle/pause | 9 | ~0% |

Avg interval 4.31 ms, p50 4 ms, p95 4 ms, p99 8 ms — a 64 769-frame sample.

### Path that landed the improvements

The 240 Hz vblank budget is 4.17 ms, so even small scheduling jitter or per-frame overhead is fatal. Pre-optimization the same setup achieved 23.9 % native at 240 Hz; the cumulative effect of these commits walked it to 98 %:

1. **asio-driven PAGE_FLIP_EVENT monitor** (`6bab1163`). Drains the drm fd on the platform task runner instead of waiting for the rasterizer to poll inside `WaitForPendingFlip`. Decouples baton return from Present cadence and is the prerequisite for the next commit.
2. **Wired `FlutterVsyncCallback`** (`226a9158`). Lets Flutter lock its frame pacer to actual vblank instead of its internal wall-clock scheduler. `IVI_DRM_VSYNC=0` reverts to wall-clock for bisection.
3. **Per-thread RT priority via `thread_priority_setter`** (`5ae8ae50`). Flutter's rasterizer gets `SCHED_FIFO` prio 2; UI thread gets `SCHED_FIFO` prio 1; background pool gets `SCHED_BATCH`. Gated by `IVI_DRM_RT` because a runaway RT thread is unrecoverable without a hard reset. Eliminating raster-thread preemption jitter is the single biggest contributor at high refresh rates. **Counter-intuitive:** prio 2 outperforms prio 10 by ~57 percentage points at 240Hz — at higher prios the rasterizer can starve the very amdgpu / ksoftirqd kthreads that signal the GPU fences `glFinish` is waiting on.
4. **Composite-path gating + direct-scanout fast path** (`85a78d10`). `PresentLayers` skips its GL composite block when no Flutter layer needs composition, and tries direct-scanout (set `PixelFormat` + `FbModifier` + `REFLECT_Y` rotation on the layer) when the primary plane's rotation bitmask allows it. On hardware that supports `REFLECT_Y` the per-frame compositor cost drops from ~7 ms → ~0.16 ms (43×); on hardware that doesn't, the path falls back cleanly to the prior composite cost.
5. **Composite profiling** (`bda9c638`). The instrumentation that made the cost breakdown legible.

### Where the remaining 2% comes from

The 1.8 % at 120 Hz buckets are individual frames missing the next vblank by a few hundred microseconds. Per-stage profiling on the same workload shows `compose` averaging ~5 ms with occasional max excursions of 7–15 ms (Flutter render spikes from text layout or texture upload). Eliminating those would need work on the Flutter side, not the compositor. The compositor itself is verified efficient: `commit` averages 0.02–0.06 ms.

### Direct-scanout (when REFLECT_Y is available)

On hardware with at least one CRTC plane supporting REFLECT_Y (modern Intel / Mali / newer amdgpu generations), `PresentLayers` switches to direct-scanout. Single-fullscreen-BS frames bypass GL composition entirely:

| Path | wait | compose | commit | total |
|---|---:|---:|---:|---:|
| Composite (REFLECT_Y unavailable) | 1.69 ms | 5.26 ms | 0.06 ms | 7.00 ms |
| Direct-scanout (REFLECT_Y available) | 0.00 ms | 0.15 ms | 0.01 ms | **0.16 ms** |

The 43× compositor speedup expands the per-frame headroom at any refresh rate. On a 240 Hz panel where the budget is 4.17 ms, going from "7 ms compositor + Flutter render" to "0.16 ms compositor + Flutter render" turns "always missing one vblank" into "always making vblank."

The probe happens once in `InitPlaneAllocator`; the log line is `[DrmCompositor] direct-scanout REFLECT_Y available: yes|no`. Operators can read it once at startup to know which path their hardware will take.

#### Multi-buffered BS + explicit sync (how direct-scanout works on every driver)

Direct-scanout binds Flutter's backing-store gbm_bo directly to the primary plane (no intermediate composite BO). Two races have to be eliminated for this to be visually correct on every driver:

1. **BS recycle race.** Flutter wants to start frame N+1 immediately after PresentLayers returns; if the BS is single-buffered, Flutter's writes trample the BO that the kernel is still scanning out. amdgpu / Intel mask this via implicit dma-fence sync — the kernel holds the BO during scanout and the GPU stalls Flutter's next write. `nvidia-drm` (validated on Jetson Orin L4T R36.4.7) does **not** insert that fence; the race produces visible whole-frame flicker.
2. **GPU-write completion race.** Even with multi-buffering, the kernel can scan out a BO before Flutter's GPU writes to it have actually landed in memory. amdgpu / Intel implicit-sync also covers this. `nvidia-drm` doesn't.

The backend solves both with a **3-slot BS pool + IN_FENCE_FD**:

- Each Flutter BS owns a pool of 3 `gbm_bo`s. `PresentLayers` rotates the FBO's color attachment between slots after every commit — Flutter's frame N+1 renders into a different BO from the one the kernel is scanning out. Slot release is event-driven via `PAGE_FLIP_EVENT`, so any pool size ≥ 2 is correctness-safe; default 3 gives one slot in flight + one queued + one ready to render.
- Before the atomic commit, the backend creates an `EGL_SYNC_NATIVE_FENCE_ANDROID` fence and attaches its dup'd FD to each direct-scanout layer as the plane's `IN_FENCE_FD` property. The kernel waits on the fence (asynchronously, kernel-side) before scanning out the BO. Flutter's writes are guaranteed visible at scanout time without a synchronous user-space stall.
- When the EGL native-fence-sync extension is missing, on a driver the plane path does not fence by default, or with `--drm-explicit-sync no`, the plane path falls back to a synchronous `glFinish` before commit. The picture is the same, but the raster thread waits out the GPU every frame: on a Raspberry Pi 4 three Rive scenes at 1280x1440 run at 20 to 27 fps with it and at 34 to 39 with the fence.

Pool size auto-scales: BSes get 3 slots only when `any_plane_supports_reflect_y_` is true (i.e. direct-scanout is reachable). Drivers without REFLECT_Y or with the universal kill-switch `IVI_DRM_NO_DIRECT_SCANOUT=1` keep pool_size=1 to avoid 3× GBM allocation footprint on memory-constrained targets.

Those three are all the full-screen buffers an app without platform views needs, plus the frame queue's fourth. The two composition buffers are made when a frame first has to be composited into them (at startup in framed mode where no overlay plane takes Flutter's buffers), and the context is current without the GBM window surface until a frame goes through the GL fallback, where the driver has `EGL_KHR_surfaceless_context`. On a Raspberry Pi 4 at 1280x1440 that is 21 MB of display memory instead of 42, or 28 instead of 49 with the queue in use.

Validated end-to-end on `nvidia-drm` Jetson Orin L4T R36.4.7: clean 60 Hz lock at 1440p with the full direct-scanout speedup, no visible flicker. Composite path remains the safe fallback via `IVI_DRM_NO_DIRECT_SCANOUT=1` if a new driver release ever exhibits a regression.

### CPU clock

The `ondemand` governor, the default on Raspberry Pi OS, picks the clock by how busy the CPU is, and a video alone does not keep it busy. On a Raspberry Pi 4 it stays at 720 to 800 MHz while one 1080p H.264 video plays under an animated UI, which then runs at 47 to 50 fps; at the top clock, 1500 MHz, the same app holds 60. Where video has to be smooth, select the `performance` governor, at the cost of power and heat:

```sh
echo performance | sudo tee /sys/devices/system/cpu/cpufreq/policy0/scaling_governor
```

### Framed mode

An app smaller than the mode (`-w`, `--height`) is centered on an overlay plane, over a black background on the primary. Where that plane takes Flutter's buffer format and REFLECT_Y, a frame of Flutter's content alone is shown from Flutter's own buffer. A frame with a platform view, the debug HUD or anything else over it is composited first. Both wait for the GPU with a fence where the plane path does. On a Raspberry Pi 4 at 1000x900 a Rive scene runs at 37 to 38 fps this way and at 35 composited; a Raspberry Pi 5 keeps 60 either way. The startup log says which it is ("Flutter's buffer on the plane" or "composited").

V3D cannot sample the linear buffers its display scans out: the driver copies such a buffer whole for every draw it is held in. After compositing, `GlCompositor::ForgetTexture` has the driver let go of it, or every later draw of Flutter's that samples nothing would copy it again. `V3D_DEBUG=perf` prints a line for each copy.

### Tegra L4T (nvidia-drm) — measured numbers

Measured on Jetson Orin (`nvidia-drm`), L4T R36.4.7 / kernel 5.15.148-tegra, LG UltraGear+ on DP-1, `flutter/examples/image_list`, `IVI_DRM_RT=1 IVI_DRM_VSYNC=1 IVI_DRM_PROFILE=1`. Default config — multi-buffered BS pool (3 slots) + IN_FENCE_FD active. Steady-state means computed from the last 4 profile windows (= 240 frames) of each run; numbers reproduced across two independent runs at each refresh rate.

**2560×1440 @ 60 Hz** (panel preferred mode, vblank budget 16.67 ms):

| Stage | mean (steady) | max | vs GL composite |
|---|---:|---:|---:|
| wait | 9.17 ms | 9.65 ms | ~equal |
| compose | 0.79 ms | 1.02 ms | -2.76 ms |
| commit | 0.63 ms | 0.97 ms | -0.16 ms |
| **total** | **10.59 ms** | 11.38 ms | **-3.69 ms** |

Clean 60 Hz lock with **6.08 ms vblank headroom**. Direct-scanout compose is ~0.8 ms (vs ~3.6 ms when the same workload routes through GL composite) — `IN_FENCE_FD` keeps the GPU-wait kernel-side rather than stalling our user-space thread.

**1920×1080 @ 120 Hz** (`--drm-mode=1920x1080@120`, vblank budget 8.33 ms):

| Stage | mean (steady) | max |
|---|---:|---:|
| wait | 2.46 ms | 3.93 ms |
| compose | 1.03 ms | 1.79 ms |
| commit | 0.71 ms | 1.27 ms |
| **total** | **4.20 ms** | 6.20 ms |

Clean 120 Hz lock with **4.13 ms vblank headroom**. Steady-state flip cadence measured at 8.33 ms ± 0.08 ms — the panel's vblank period to single-digit microsecond precision. GL composite alone (i.e. without direct-scanout) cannot make 120 Hz on this hardware: its compositor cost sits at ~3.4 ms baseline, which combined with Flutter render variance pushes individual frames past the 8.33 ms budget.

**Reproducibility:** the steady-state totals above replicate within ±5% across multiple independent runs at each refresh rate. Image-decode hitches during `image_list` startup produce one frame near the budget edge in each run; after Flutter's loading phase completes the cadence locks cleanly.

**Out of reach (not yet validated):** 240 Hz at any resolution; 120 Hz at 1440p (panel doesn't expose this mode on DP-1 — see `--drm-list-modes` output).

---

## File map

```
shell/backend/drm_kms_egl/
  drm_backend.{h,cc}      DRM device + GBM + EGL; saved CRTC
  drm_compositor.{h,cc}   Plane allocator + GL fallback (BUILD_COMPOSITOR)
  drm_cursor.{h,cc}       KMS HW cursor (HAVE_DRM_CURSOR)
  drm_capture.{h,cc}      SIGUSR1 snapshot diagnostic (HAVE_DRM_CAPTURE)
  drm_session.{h,cc}      libseat session + udev hotplug
  driver_probe.{h,cc}     Auto-knob resolution + EDID readout
  README.md               this file

shell/display/drm_display.{h,cc}  DrmDisplay (owns DrmSession + DrmSeat)
shell/input/drm_seat.{h,cc}       libinput + xkbcommon + KeyRepeater

third_party/drm-cxx/              vendored drm-cxx submodule
.github/workflows/drm-kms.yml     CI workflow (gcc + clang + vkms-smoke)
.github/actions/setup-libdisplay-info/  build libdisplay-info ≥0.2.0
```

---

## References

- [drm-cxx][drm-cxx] — vendored at `third_party/drm-cxx`; the bulk of
  the KMS API ergonomics live there.
- [DRM kernel docs][drm-kernel] — `IOCTL_MODE_ATOMIC`, plane types,
  property semantics.
- [systemd-logind seat API][logind-seat] — the canonical libseat
  backend on most distros.

[drm-cxx]: https://github.com/jwinarske/drm-cxx
[drm-kernel]: https://docs.kernel.org/gpu/drm-kms.html
[logind-seat]: https://www.freedesktop.org/software/systemd/man/sd-login.html
