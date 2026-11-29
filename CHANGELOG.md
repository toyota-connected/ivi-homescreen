# Changelog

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
