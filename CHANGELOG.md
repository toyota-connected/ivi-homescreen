# Changelog

## v3.4.1

Fixes for the DRM backends, a deployment guide and sample systemd units.
Update if a device runs drm-kms-vulkan and switches consoles, runs a DRM
backend as a user outside the video group, drives a display without plane
support, or turns the picture with `--drm-rotation`.

### Fixes

- drm-kms-vulkan no longer crashes on a quick switch to another console and
  back. It also no longer fails a commit with EBUSY after such a switch, and it
  starts on a system that has no console on the display (#1104)
- the DRM backends find the outputs when the shell may not open the card
  itself, as under the sample systemd unit. Before, they knew of none, and a
  display that was unplugged or plugged in went unnoticed. A second card that is
  watched for its outputs only still needs that permission (#1107, #1109)
- drm-kms-vulkan with `--drm-rotation` turns the picture on the GPU when the
  display lists the angle but refuses it for the GPU's buffers. On the RK3588,
  90 and 270 came out unrotated and stopped after about three frames. A build
  without `BUILD_COMPOSITOR` cannot do this, and refuses to start instead
  (#1111)
- drm-kms-egl no longer stays a refresh behind after a late frame on a display
  without plane support. On the DSI panel of a Raspberry Pi 5, touch to screen
  goes back to 22-30 ms, where it could stay at 41-48. The GPU now also starts
  on a frame before the wait for the one ahead. With `--drm-rotation 90` on an
  RK3566 a heavy scene draws about a third more frames with Skia; with
  Impeller, already at the display's rate there, it costs about 20 % more CPU
  time (#1106, #1113)

### Deployment

- the Wayland backends warn at startup on a display that can show old frames
  when the compositor puts a window straight on a plane, as on a Raspberry Pi 4.
  Video jumps back and forth there unless Weston runs with
  `WESTON_FORCE_RENDERER=1`, which the deployment guide now describes (#1112)
- a guide for product images, with a systemd unit for the Wayland backends and
  one for the DRM backends: [docs/deployment](docs/deployment/README.md) (#1105)
- builds with a Wayland backend write `wayland-codegen.txt`, which records the
  code generator, the protocols and the generated headers by their SHA-256.
  `IVI_WL_SCANNER_SHA256` makes configure fail on any other generator. Empty by
  default, which checks nothing (#1105)

### Removed

- the compositor-surface plugin path, which has not been compiled since March
  2024, with its headers and plugin templates. Platform views do not use it
  (#1108)

## v3.4.0

The shell now exits with an error when its compositor is gone or the GPU
hangs, where it used to hang too. The DRM backends no longer stay a frame
behind, and drm-kms-egl can redraw only what changed. Update if a device runs
the DRM backends or needs the shell to come back after a compositor or GPU
failure.

### Upgrading

- the shell exits with code 1 in three cases where it used to wait without an
  end: the Wayland compositor goes away, it does not answer for 5 seconds at
  start-up, or the GPU does not finish a frame for 5 seconds with a DRM backend.
  Have the service restart on failure, with a rate limit (#1096)
- a compositor that opens its socket more than 5 seconds before it answers, for
  example with socket activation, now needs that restart too (#1096)
- drm-kms-egl has two small costs. An animated page on a Raspberry Pi 4 reaches
  the screen about 2.5 ms later after a touch, 27.1 ms from 24.5 (#1095). On an
  RK3588 a heavy scene takes 2 to 3 % more CPU time than with v3.3.0

### DRM backends

- drm-kms-egl and drm-kms-vulkan no longer stay a refresh behind after one late
  frame. On a Raspberry Pi 4, touch to screen on an animated page goes from
  36-44 to 27-28 ms with drm-kms-vulkan, and a still page with a spinner takes
  15 % less CPU time with drm-kms-egl. A display without plane support, such as
  the DSI panel of a Raspberry Pi 5 with drm-kms-egl, can still stay behind
  (#1095)
- `--drm-compositor=root` redraws only what changed, with drm-kms-egl. On a
  Raspberry Pi 4, a still page with a spinner takes 12 % less CPU time. It
  shows no platform views and needs Skia and a single output. Off by default
  (#1099)
- the second picture at start-up comes about 35 ms sooner with drm-kms-egl on a
  Raspberry Pi 4 (#1098)

### Fixes

- drm-kms-egl no longer crashes on exit on a Jetson. With Mesa it read and wrote
  freed memory there, and so did headless-egl (#1102)
- a Wayland session whose compositor was killed kept one CPU core busy and did
  not exit (#1096)
- requests to a Wayland compositor that reads slowly are sent as soon as there
  is room, without waiting for an event from it (#1096)
- drm-kms-egl no longer reuses a buffer the display may still be reading when
  the GPU takes more than a second or two for a frame (#1096)
- drm-kms-egl puts integer vertex attributes back as integers after it
  draws. As floats, they could make Skia draw small shapes from the wrong place
  or not at all (#1095)
- a fence counts as done only when it has signaled, not when its file is closed
  or hung up (#1101)

### Dependencies

- drm-cxx 5.5.1, from 5.4.0 (#1097, #1101)
- wayland-cxx-scanner 1.1.0, from 1.0.1 (#1097)

## v3.3.0

Faster and smoother frames on drm-kms-egl and wayland-vulkan, with less memory
and CPU use on drm-kms-egl. drm-kms-vulkan shows a correct picture on a Jetson.
Update if a device runs drm-kms-egl or wayland-vulkan, uses drm-kms-vulkan on
NVIDIA, or runs more than one plugin that draws textures.

### Upgrading

- a shutdown that takes longer than 10 seconds is cut off, with an error in the
  log and exit code 1. `IVI_SHUTDOWN_TIMEOUT_MS` sets the limit, 0 removes it.
  A product whose teardown needs longer has to raise it (#1093)
- drm-kms-egl can queue a frame, for up to a frame more delay. It does so by
  itself, and only where it measures at least 7 % more frames.
  `IVI_DRM_FRAME_QUEUE=0` turns that off, 1 queues whenever it can (#1078,
  #1082)
- one 1080p H.264 video on a Raspberry Pi 4 plays 1 to 2 fps slower with the
  `ondemand` CPU governor. The shell uses less CPU, so the governor picks a
  lower clock. At a constant 1500 MHz it plays at the full rate (#1087)
- `FlutterDesktopTextureMakeCurrent` waits while another plugin's thread has
  the texture context, for up to a second, and then returns false. Plugins need
  no change (#1086)

### drm-kms-egl

- the display waits for the GPU, where the raster thread did. On a Raspberry
  Pi 4, Rive's hero scene goes from 27.5 to 38.6 fps. On by default with `vc4`
  (Raspberry Pi 4 and 5) and `msm_drm` (Qualcomm); `--drm-explicit-sync yes`
  asks for it elsewhere (#1077)
- the frame queue raises a heavy scene from 30 to 44.5 fps on one arm64 device.
  A Raspberry Pi 4 gains about 3 fps in one scene. A Raspberry Pi 5 gains
  nothing, so it stays off there (#1078, #1080, #1082)
- an easy scene no longer drops to about 36 fps for seconds at a time on a
  Raspberry Pi 4 (#1081)
- an app without platform views holds three full-screen buffers instead of six
  or seven, which saves about 40 MB on a Raspberry Pi 4 and 5 at 1280x1440
  (#1083)
- one display call a frame instead of about four, and no polling for the flip.
  A frame costs 6 to 11 % less CPU time on a Raspberry Pi 4 (#1087)
- framed mode, with a view smaller than the display, is 3 to 9 times as fast on
  a Raspberry Pi 4 and 5 (#1085)
- on display controllers with several primary planes, frames drawn with GL show
  after a commit with planes. Every flip failed before, and in direct-overlay
  mode the screen stayed empty (#1079)
- `msaa_samples` works with drivers that refuse to resolve into a scanout
  buffer, if they have `GL_EXT_multisampled_render_to_texture` (#1079)

### Vulkan

- on NVIDIA's proprietary driver, drm-kms-vulkan shows a correct picture. On a
  Jetson Orin it was unreadable (#1092)
- drm-kms-vulkan no longer loses frames that take the GPU longer than 100 ms
  (#1091)
- wayland-vulkan starts frames on time and keeps the GPU busy. On an AMD
  desktop, a heavy 3D scene goes from 45 to 60 fps, and light scenes reach the
  screen in 17 ms instead of 33. This needs Mesa 25.0 or later and a compositor
  with `wp_fifo_manager_v1`; without them the pacing stays as it was (#1088)
- the shell warns when Impeller runs on a Raspberry Pi with Mesa before 26.3.
  On a Raspberry Pi 5 with 26.2.2, Rive scenes that hold 60 fps on 26.3.3 run at
  2 to 10. Use a newer Mesa, Skia or an EGL backend (#1090)

### Fixes

- a stop request ends the shell even if a graphics driver or a plugin is stuck.
  It kept the display until SIGKILL (#1093)
- plugins that draw textures from their own threads no longer crash the shell
  when two of them do so at once (#1086)
- on Wayland, an app no longer freezes with an empty window when the compositor
  does not report a frame's presentation. Mutter does this for some frames as a
  window opens (#1089)

## v3.2.2

Fixes for Impeller on the Vulkan backends, for GL textures, and for the GL
compositor of drm-kms-egl. Update if an app uses Impeller with a Vulkan
backend, creates and disposes video players or cameras more than once, or
captures pictures with `RepaintBoundary.toImage` on an i.MX 8M Plus.

### Upgrading

- a GL texture gets an id that is never handed out again, where it had its GL
  name for an id. The driver reuses a name once its texture is deleted, so a
  new video player could get the id, and the events, of one just disposed.
  The name still works as an alias, so a plugin that shows, marks and
  unregisters its texture by name works as before; the shell logs one warning
  when a frame is asked for that way. A plugin should use the id
  `RegisterTexture` returns, as ivi-homescreen-plugins v3.0.8 does (#1070)

### Impeller with Vulkan

- with wayland-vulkan, Impeller draws. With the compositor built in, the
  window stayed empty on engines before 3.52, which cannot render Impeller
  into a Vulkan image the shell provides. The shell now presents Impeller
  through the root surface on those engines. A new `--wayland-compositor
  auto|on|off` (`backend.wayland.compositor`, `HOMESCREEN_WAYLAND_COMPOSITOR`)
  overrides the choice (#1064)
- with an engine from 3.52, drm-kms-vulkan and wayland-vulkan take the
  compositor under Impeller as under Skia, so platform views are drawn. The
  shell finds out from the engine library it loads; nothing is configured
  (#1067)
- with such an engine, drm-kms-vulkan adds its further outputs under Impeller
  without `--drm-compositor planes` (#1068)

On the root surface, added views are refused with an error and platform views
are not drawn.

### Fixes

- with the GL compositor of drm-kms-egl, `RepaintBoundary.toImage` returns
  the current picture, and a plugin's texture shows in it. It returned the
  same picture again and again, with a video black in it. That compositor is
  the default on an i.MX 8M Plus (#1065)
- a shell built with `BUILD_COMPOSITOR=OFF` gives plugins
  `ihs_pv_post_platform_task` and `ihs_pv_is_platform_thread`. Without them
  the video player had to block the platform thread while it probed a source
  (#1069)
- drm-kms-vulkan builds with `BUILD_HUD=OFF` (#1074)

### Tests and CI

- CI builds all four backends with the HUD off (#1075)
- the two vkms tests of the repaint window no longer depend on the machine's
  timing (#1073)
- `multi_view_test` logs where each pointer event is (#1071)

## v3.2.1

Three fixes for the Wayland backends. Update if a device can start without a
monitor, or if its windows change size with wayland-vulkan.

- the shell starts when no output is connected. It crashed at startup (#1060)
- with wayland-vulkan, a frame larger than its window is cut to fit. The shell
  drew past the edge of the window's image when a window got smaller, and on an
  i.MX 8M Plus for as long as one was larger than it started (#1061)
- with wayland-vulkan on an i.MX 8M Plus, a window can grow. Made fullscreen,
  it showed the top-left part of the picture, stretched (#1062)

On the i.MX 8M Plus the Vulkan validation layer reports
`VUID-VkSwapchainCreateInfoKHR-pNext-07781` when a window grows. The driver
gives a wrong size limit there, and it is safe to ignore.

## v3.2.0

One engine can drive several outputs on both DRM backends and both Wayland
ones, each with its own view. Apps can ask for system, output and backlight
information over a new `ihs/platform` channel, and Flutter gets the system's
languages.

### Upgrading

- Flutter gets the languages in `LANGUAGE`, `LC_ALL`, `LC_MESSAGES` and `LANG`,
  where it always got en-US. A device that sets one of them to another language
  switches its apps to it. With none set, or `C`, it is still en-US (#1055,
  #1057)
- the Flutter pin goes from 3.47.2 to 3.50.2 (#923, #951)
- plugins are destroyed when the shell shuts down, after the engine stops.
  Their destructors never ran before (#927)
- the `ihs_shared` ABI goes from 1.23 to 1.31, with additions only

### Several outputs

- each additional `[[view.output]]` is a view of its own, with its own display,
  pixel ratio and frame clock, on drm-kms-vulkan, wayland-egl and
  wayland-vulkan as on drm-kms-egl (#970, #972, #975, #981, #1000)
- platform views work in any of an engine's views (#978)
- on the DRM backends, outputs can be on more than one card, with one seat
  session for all of them. A card is released once its outputs are all gone
  (#1001, #1003, #1019, #1050)
- an additional output takes a `mode` (#1045), is parked while its connector is
  gone (#1034), and follows a monitor of another resolution, as the first
  output does (#1047, #1049)
- pointer, touch, cursor, HUD and view focus reach additional DRM outputs
  (#1040, #1044)
- outputs of one card stay off each other's planes on drm-kms-vulkan (#1017)
- keyboard focus and text input go per view on Wayland (#1020)
- view 0 binds to its output by handle, for compositors that send no output
  names (#976)

### The ihs/platform channel

- system, memory and network information (#993)
- each view's output, and an event when one changes (#994)
- `setPixelRatio` and `resetPixelRatio`, `resize` and `resetSize` (#996, #997)
- the screen backlight: read and set it, matched to its output (#999, #1014)
- the Dart side is `packages/ihs_platform`

### Configuration

- `[view] reference_dpi` and `--reference-dpi` derive the pixel ratio from the
  panel's density, on the DRM backends (#948, #969)
- `[global] memory_pressure` tells the engines when memory runs low, so apps
  drop their caches. Off by default (#1015)
- `[view.engine] runtime_mode = "jit_release"` turns Dart asserts off for a
  jit_release engine (#988)

### Security

- `BUILD_SECURITY_HARDENING` adds a `[security]` table that can log, or stop
  the shell, when a tracer is attached or a library is injected through the
  loader, and check the engine's persistent cache for tampering. Off by
  default, in the build and in the table (#1026, #1027, #1028, #1030, #1032)

### DRM/KMS

- `drm-lease-manager-{vulkan,egl,software}` scan out on a lease from the AGL
  DRM lease manager (#1011, #1013). A lease can hold several outputs (#1018)
- drm-kms-vulkan runs on GPUs with no DRM format modifiers, and on VeriSilicon
  (i.MX 8M Plus) with linear images and CPU fences (#928, #929, #930, #934)
- drm-kms-vulkan draws the cursor into the frame when there is no cursor plane
  (#932), and adopts a refresh-only mode change (#944)
- on a Raspberry Pi 4, drm-kms-vulkan always scans out contiguous memory, where
  the screen could stay black (#1039), and a view whose buffers the display
  cannot follow is composited, where it could stop and jump between old frames
  (#1046)
- only a frame with a platform view waits for the repaint window, and on
  drm-kms-egl the window follows the composite time (#982, #984, #998)
- drm-kms-egl: races between flips and teardown are fixed, and a platform view
  on a plane no longer starts at 30 fps on a Raspberry Pi 4 (#1053)
- drm-kms-egl adopts a resolution change with the compositor on (#986)
- a card that comes from the seat without DRM master is refused at startup,
  with the reason (#945)
- plugin textures show on drm-kms-egl (#917)
- exit no longer frees the GBM device twice on Vivante EGL (#942)
- drm-cxx 5.4.0: the cursor does not flash at its old place when it crosses
  outputs, and a console switch leaks no fds (#1048, #1051, #1054)

### Wayland

- every seat's pointer, keyboard and touch work at the same time (#1021)
- the engine is called on its platform thread, on every backend, and the
  pointer event sequence is fixed (#960)

### Headless

- plugin textures show on headless-egl (#917, #920)
- headless-egl keeps rendering when the encoder cannot start, and
  `IVI_ENC_SINK=none` renders without one (#989, #990)

### Platform views and textures

- a texture producer can pace itself to the engine's frames, or to the display
  of any view (#952, #981)
- a factory is told which Flutter view to expect (#987)
- the shell reports how long a view's frame takes to reach the screen (#939)
- a GL texture the producer names again each frame (#950), and the texture
  registrar for a library with no plugin registrar (#949)
- plugins can hold off teardown while they use the GPU, and teardown waits up
  to 500 ms for them (#922, #926)
- the native context queries work with `BUILD_COMPOSITOR=OFF` (#925)
- a create that makes no view is reported to the app, and shared-memory views
  find a device on Vulkan drivers that do not name one (#937)
- wayland-vulkan reports that it has no GL context, so a plugin does not draw
  into nothing (#924)

### Shell

- a message a plugin sends from its own thread never waits for the platform
  thread, which could deadlock or hang the exit (#931, #1033)
- a plugin that waits for the Vulkan queue to go idle no longer stalls the
  raster thread (#943)
- the first log calls from several threads no longer race (#947)

### Location

- `kalman.ctrv` finds its course before it runs on it, uses the one a fix
  reports, and its noise no longer depends on the measurement rate (#1037,
  #1041, #1043)

### Build, tests and docs

- packages carry `LICENSE` and `THIRD_PARTY_NOTICES` (#916)
- the SBOM is also written as SPDX 2.3 (#935)
- the dual-output display tests and the Wayland smoke test run in CI (#921,
  #1052), and skipped test cases are listed (#936)
- `ihs_shared` is built with the sanitizer the build asks for (#940)
- the vkms tests run one at a time (#1016), and unit tests link without a GL
  backend (#933)

### Contributors

Daniel Kastl, Joel Winarske, Stefan de Kraker

## v3.1.0

Platform views now draw every mutation Flutter gives them, `--drm-rotation`
works on displays with no plane rotation, and several paths that held a
Raspberry Pi at 30 fps are fixed.

### Platform views

-drawn at their opacity, scaled size, clip rect and rounded clip, and under
 rotation, skew, mirroring and perspective, with smoothed edges (#871, #874,
 #877, #878, #879, #883, #886, #890)
-a view turned by a multiple of 90 degrees or mirrored stays on its plane on
 the DRM backends (#899)
-an overlay store blends only the part Flutter painted, on all four
 compositors (#902, #905, #906)
-the wl_subsurface route is retired.  Nothing registered a subsurface, and the
 texture route draws every mutation (#907)
-a dma-buf sized to the image imports on v3dv, which GStreamer's waylandsink
 dumb buffers needed (#911)
-a sampler left bound by the renderer no longer turns a GL-composited view
 black (#841)

### DRM/KMS

-`--drm-rotation` turns the picture on the GPU where no plane can, on
 drm-kms-egl with or without the compositor and on drm-kms-vulkan.  An angle
 that can't be served is refused at startup with the reason (#849, #850,
 #851, #852, #853)
-additional `[[view.output]]` entries follow a VT switch, resume and mode
 changes, and can be rotated (#853, #858)
-drm-kms-egl renders Flutter into a multisampled framebuffer and resolves it,
 so Impeller anti-aliases there (#861)
-the configured `[view] pixel_ratio` reaches the window metrics (#859)
-the plane path backs off when KMS refuses a view's buffer or held frames keep
 repeating, and the back-off doubles while a shape keeps failing (#891, #892,
 #904)
-the repaint window can widen to three quarters of a refresh (#882)
-drm-kms-vulkan leaves the composite room in the repaint window, and its
 scanout ring covers the stores the planes hold (#900, #903)
-drm-kms-egl keeps one framebuffer per scanout buffer.  Removing one per frame
 could hold a GL-composited session at 30 fps after a GPU overload on a Pi 5
 (#914)

### Wayland

-each seat has its own input devices and text input, and a device moves to
 another seat when its seat drops it (#893, #908, #909)
-cursor kinds resolve through the shared table, where only the basic arrow
 worked before (#894)
-wayland-vulkan doesn't crash when a swapchain rebuild fails, and shutdown
 leaves the device valid when the compositor has stopped answering (#843,
 #847)
-wayland-egl multisamples the backing store under Impeller only (#862)

### Configuration

-`--msaa-samples` and `[global] msaa_samples` set the sample count at launch.
 `BUILD_EGL_ENABLE_MULTISAMPLE` now only sets the wayland-egl default (#839)
-the CLI reference in `shell/configuration/README.md` is regenerated and
 checked in CI where there is a binary (#846)

### Engine

-the AOT snapshot stays mapped after engine shutdown.  An isolate started with
 `Isolate.spawn` could run from unmapped code and crash on exit (#860)

### Build

-emb flatpak-sdk targets build the host scanner, and clang uses libstdc++
 when the sysroot has no libc++ (#887, #888, #898)
-the wayland-cxx-scanner augment is pinned by sha256 (#901)
-`BUILD_COMPOSITOR=OFF` with unit tests builds again (#895)

### Tools and docs

-pv_bench: `PV_BENCH_VIEWS` and `PV_BENCH_SCALE`, and tiled buffers come out
 right (#873, #875, #884, #889)
-a Broadcom SAND modifier with no column height prints bare (#870)
-CONTRIBUTING, SECURITY, a code of conduct and issue forms.  The README is a
 quick start, and build details are in `docs/BUILDING.md` (#912)

### Contributors

Ahmed Adel Wafdy, Jon Henderson, Joel Winarske, Markus Haberlander, Tomás
Sasovsky

## v3.0.0

The v2 shell drove one Wayland display through one of two backends chosen at
build time. v3 is a display-target layer: eight backends, any combination
compiled in, the active one resolved per view at runtime.

### Backends

-no longer mutually exclusive. every `BUILD_BACKEND_*` may be ON together and
 `BackendRegistry` resolves the active one per view, so one process can drive
 heterogeneous targets
-new: DRM/KMS on EGL and on Vulkan, software (CPU, no GPU or display needed),
 Wayland leased-DRM, headless EGL, headless Vulkan
-v2 had wayland-egl and wayland-vulkan, and a Wayland DRM backend that was off
 by default

### Compositing and platform views

-`BUILD_COMPOSITOR` adds the FlutterCompositor backing-store path, so
 platform-view layers interleave with Flutter content instead of being drawn
 under or over all of it
-platform views reach a KMS plane on the DRM backends and a wl_subsurface on
 Wayland, with dma-buf import where the driver allows it
-`BUILD_COMPOSITOR_DMABUF_EXPORT` exports a view's buffer to a consumer
-`BUILD_HUD` draws a Dear ImGui overlay of per-frame cost, behind `IVI_HUD`

### Shells

-xdg, agl, ivi and simple, selected with `--shell` or resolved automatically
-the AGL shell carries the window-management facet: background and panel roles,
 the activation area, and the `ready` handshake

### New subsystems

-accessibility semantics tree, with an AccessKit adapter
-crash handler; the DSN comes from `SENTRY_DSN` in the environment at runtime
-output manager: per-view output binding, and the transitions a view sees when
 its output appears, moves, is lost or is reconfigured
-input, logging, profiling (frame cost and motion-to-photon), vsync providers,
 watchdog, and an OSGi multi-bundle host
-`BUILD_MCP` exposes a control surface; `BUILD_FUZZERS` builds
 coverage-guided targets

### Build

-the Wayland protocol bindings are generated at build time by
 wayland-cxx-scanner, which runs on the build host
-`ENABLE_STATIC_LINK` links the C++ runtime statically, verified after the link
 rather than assumed
-sanitizer builds for the unit tests, and the suite runs under address, thread
 and undefined

### Testing

-77 unit test directories and 14 integration applications
-a DRM harness that runs against vkms, and a headless Wayland smoke that
 renders a frame and checks it is not blank

### Packaging notes

-the project version is `3.0.0`. `BUILD_NUMBER` is separate and identifies the
 CI run that produced a binary, where before the two were folded together and
 a 3.0 branch reported `1.0.<run id>`
-the startup banner reports it: `ivi-homescreen 3.0.0 (build N) -- <branch> @
 <hash>`, where before it named a branch and a hash alone. the build number is
 only there when CI supplied one, so a local build reads
 `ivi-homescreen 3.0.0 -- <branch> @ <hash>`. the hash still carries `-dirty`
 for a build from a modified tree, so a release build and a developer build at
 the same commit are told apart
-`--backend` selects among whatever was compiled in, so a package can ship one
 binary for several targets
