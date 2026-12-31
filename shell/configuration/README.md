# Configuration

Parses the process's runtime configuration — the command line plus one or more
`config.toml` files — into a `std::vector<Configuration::Config>`, one entry per
view, that the rest of the embedder consumes. This is the single place where CLI
flags, per-bundle TOML, a master `--config` file, environment variables, and
built-in defaults are layered into a final answer.

Everything downstream (`App`, `FlutterView`, the backends, the crash handler,
the watchdog) reads a resolved `Config`.

## Features

| Capability | Status | Toggle / scope |
|---|---|---|
| CLI parsing (`cxxopts`) | Built-in | Always |
| Per-bundle `config.toml` (`-b`) | Built-in | Always |
| Master `--config` file with multiple `[[view]]` | Built-in | Always |
| Per-view layering (defaults → bundle → master → CLI) | Built-in | Always |
| `HOMESCREEN_DRM_*` / `HOMESCREEN_LEASE_*` env overrides | Built-in | DRM / leased-DRM knobs only |
| Accessibility feature bit-mask normalization | Built-in | Always |
| Multi-output binding (`[[view.output]]`) | Built-in | Always |
| `[global]` | Built-in | Always |
| `[sentry]` | Optional | See [`CrashHandler`](../../docs/specs/ARCHITECTURE.md) |
| `[watchdog]` | Optional | See [`Watchdog`](../../docs/specs/ARCHITECTURE.md) |
| `[hud]` appearance table | Parsed always; applied only with `BUILD_HUD` | Compositor HUD |
| Config-reference generation (docs) | Tooling | `scripts/gen_config_reference.py` |

---

## Architecture

```mermaid
flowchart TD
    argv["argc / argv"] --> PAA["ParseArgcArgv()"]
    env["HOMESCREEN_* env"] --> PAA
    PAA -->|"cxxopts + env,\nbuilds a CLI Config"| PC["parse_config()"]
    PC --> DESC{"--config given?"}
    DESC -->|no| BUN["one descriptor per -b bundle"]
    DESC -->|yes| MST["one descriptor per [[view]]\nin the master file"]
    BUN --> LOOP
    MST --> LOOP
    subgraph LOOP["per view: layer in order"]
      L1["1. bundle config.toml\n(get_toml_config)"]
      L2["2. master [global] + [[view]]\n(get_global/view_parameters)"]
      L3["3. CLI flags\n(get_cli_override)"]
      L4["4. fill remaining defaults"]
      L1 --> L2 --> L3 --> L4
    end
    LOOP --> OUT["vector&lt;Config&gt;\n(validated: ≥1 view, bundles exist)"]
```

`Configuration` is an all-`static` utility class (construction is deleted). The
public entry point is `ParseArgcArgv()`; the rest of the surface exists so the
unit tests can exercise individual layers.

- **`ParseArgcArgv(argc, argv)`** — the only entry point `main()` calls. Defines
  the `cxxopts` option groups (Global / View / Shell / Backend / DRM / Lease),
  parses argv into a single "CLI" `Config`, applies `HOMESCREEN_*` env fallbacks,
  then hands off to `parse_config()`. Prints `--help` and exits; calls
  `exit(EXIT_FAILURE)` on any fatal parse/validation error.
- **`parse_config(cli_config)`** — turns the CLI `Config` into the final
  per-view vector. Builds a list of view descriptors (from `-b` bundles, or from
  the `--config` master file's `[[view]]` entries), then for each one layers the
  four sources in order and fills defaults.
- **`get_toml_config(path, instance)`** — loads a bundle's own `config.toml`
  (the base layer). Missing file is fine (no-op); a malformed file is fatal.
- **`get_global_parameters(root, instance)`** — overlays the process-level
  `[global]` table, copying each key only when present and correctly typed.
- **`get_view_parameters(view_tbl, instance)`** — overlays one `[[view]]`
  (or singular `[view]`) table: geometry, `[view.args]`, `[view.shell]`,
  `[view.backend]` (+ `.drm` / `.lease` / `.wayland`), `[view.output]`, and `[hud]`.
- **`get_cli_override(bundle_path, instance, cli)`** — applies CLI values last
  (they win), and sets the resolved `bundle_path`.
- **`mask_accessibility_features(flags)`** — clamps the accessibility bit-mask to
  the valid `FlutterAccessibilityFeature` range.
- **`PrintConfig(config)`** — dumps a resolved config to the log at startup.

Two parsing notes that the source makes load-bearing:

- TOML has no value references, so "same as the view" defaults (activation area,
  width/height) are resolved in `parse_config()` after layering, not in the file.
- A later layer's `[[view.output]]` **replaces** an earlier layer's extra
  outputs rather than appending, so `additional_outputs` is cleared before a
  layer repopulates it.

### File map

```
shell/configuration/
├── configuration.h    # Config struct (the resolved schema) + static API
├── configuration.cc   # CLI opts, TOML, env, defaults
└── README.md          # this file
```

Related, outside this folder:

```
cmake/config_common.h.in                 # kDefaultViewWidth/Height, kDefaultAppId,
                                          #   kViewConfigToml, kApplicationName, ...
shell/display/output.h                    # homescreen::OutputMatch (the [view.output] type)
scripts/gen_config_reference.py           # generates the README config/CLI tables
test/unit_test/configuration-test-case/   # unit tests (see Diagnostics)
```

---

## Running

`Configuration` has no separate build or run step — it links into the
`homescreen` binary and runs during startup, before `App` is constructed. The
usage surface it defines — all CLI flags, all `config.toml` keys, and the
layering order — is documented in the sections below. The CLI and
configuration-reference tables are generated from this parser by
[`scripts/gen_config_reference.py`](../../scripts/gen_config_reference.py) (so
they cannot drift) and **must not be hand-edited**.

At startup the resolved config for each view is written to the log via
`PrintConfig()` (at `info` level) — `[global]`, `[view]`, and (with AGL) the
activation area. Raise verbosity with `IHS_LOG_LEVEL=debug` to see the layering
decisions and any warnings (unrecognized DRM enum values, out-of-range
`timeout_ms`, malformed input transforms, etc.).

### Command line options

`-h` / `--help` prints the grouped option list. CLI flags override TOML and apply
process-wide (a single `-w` clobbers every view's width).

A bundle (`-b`) directory has this structure:

```
  Flutter Application (bundle folder)
    data/flutter_assets
    data/icudtl.dat (optional - overrides system path)
    lib/libapp.so
    lib/libflutter_engine.so (optional - overrides system path)
```

`-b` is repeatable (one view per bundle); `--config <file>` instead points at a
master TOML listing several `[[view]]` entries (each with its own `bundle`). This
opens two 1280x1024 windows running the gallery app:

```
homescreen -b $HOME/app/gallery/.desktop-homescreen -b $HOME/app/gallery/.desktop-homescreen -w 1280 --height 1024
```

Unrecognized options (and `--engine-arg`) are forwarded to the engine command
line (`command_line_argv`); `--dart-arg` passes args to the Dart entrypoint
`main(List<String>)`. The full list below is generated from the binary's `--help`
by [`scripts/gen_config_reference.py`](../../scripts/gen_config_reference.py)
(kept in sync; do not edit by hand):

<!-- BEGIN CLI-REFERENCE (generated by scripts/gen_config_reference.py) -->

```text
Usage:
  homescreen [OPTION...]

  -h, --help        Print this help and exit
  -b, --bundle arg  Path to a bundle directory (repeatable; required unless 
                    --config is given)
      --config arg  Path to a master config.toml defining one or more [[view]] 
                    entries (each with its own 'bundle'); overrides per-bundle 
                    config.toml

 Global options:
      --app-id arg              Application id (sets [global].app_id; used by 
                                all shells)
      --xdg-shell-app-id arg    Deprecated alias for --app-id
  -t, --cursor-theme arg        Cursor theme name (e.g. DMZ-White)
  -c, --disable-cursor          Hide the pointer cursor
  -d, --debug-backend           Enable backend debug logging
      --wayland-event-mask arg  Wayland input events to mask (e.g. 
                                pointer-axis,keyboard)
      --enable-mcp              Serve the MCP surface, letting an external 
                                agent read and drive the UI (requires a build 
                                configured with BUILD_MCP)
      --msaa-samples arg        Number of samples used for multisample 
                                anti-aliasing of the rendering surface: 0, 2, 4 
                                or 8. 0 disables MSAA. Unset = 4 on a build 
                                with BUILD_EGL_ENABLE_MULTISAMPLE, else 0; on 
                                DRM EGL, unset = 0. Wayland EGL, and DRM EGL on 
                                a BUILD_COMPOSITOR build; with the compositor, 
                                Impeller only.

 View options:
  -w, --width arg               View width in px
      --height arg              View height in px
  -o, --output-index arg        wl_output index to place the view on
  -p, --pixel-ratio arg         Device pixel ratio
      --reference-dpi arg       Pixels per inch that count as pixel ratio 1.0; 
                                without -p, the pixel ratio follows the 
                                output's physical pixel density
  -f, --fullscreen              Start fullscreen
  -a, --accessibility-flags arg
                                Accessibility feature bit mask (decimal / 0x.. 
                                / 0..)
      --engine-arg arg          Engine / Dart VM switch -> command_line_argv 
                                (repeatable). Unrecognized options are also 
                                forwarded here.
      --dart-arg arg            Argument to the Dart entrypoint 
                                main(List<String>) -> dart_entrypoint_argv 
                                (repeatable)

 Shell options:
      --shell arg           Wayland compositor-protocol shell: 
                            auto|xdg|agl|ivi|simple (default auto)
      --window-type arg     AGL window role: BG|PANEL_*|NORMAL (AGL shell only)
      --ivi-surface-id arg  ivi-shell numeric surface id

 Backend options:
      --backend arg  Active backend: 
                     wayland-egl|wayland-vulkan|drm-kms-egl|drm-kms-vulkan|softw
                     are|wayland-leased-drm[-egl|-vulkan|-software]|drm-lease-ma
                     nager[-egl|-vulkan|-software] (default: env-aware -- a 
                     Wayland session selects wayland-egl, else drm-kms-egl). A 
                     bare family name (wayland-leased-drm, drm-lease-manager) 
                     picks the first available tier; a leased backend never 
                     falls back to an unleased one.

 DRM options:
      --drm-list-modes [=arg(=)]
                                List the active backend's scanout modes and 
                                exit (optional device path; defaults to 
                                --drm-device or the backend default)
      --drm-device arg          DRM device path (e.g. /dev/dri/card0)
      --drm-connector arg       DRM connector to drive (e.g. eDP-1, HDMI-A-1); 
                                default rank-picks
      --drm-pipeline-depth arg  DRM frames in flight: 1 waits for the page flip 
                                before swapping (default, lowest latency), 2 
                                queues the frame and commits it from the flip 
                                handler (one frame of headroom, up to one of 
                                latency)
      --drm-mode arg            DRM mode <WxH@R> (e.g. 1920x1080@120); default 
                                = preferred mode
      --drm-rotation arg        DRM scanout rotation in degrees, 
                                counter-clockwise: 0|90|180|270 (default 0). 
                                drm-kms-vulkan rotates on a hardware plane 
                                where one offers the angle and turns the 
                                picture on the GPU where none does; drm-kms-egl 
                                always turns it on the GPU. Refused by the 
                                software backends; ignored on Wayland, where 
                                the compositor rotates
      --drm-compositor arg      DRM compositor strategy: auto|planes|gl|root. 
                                root draws no platform views, and on 
                                drm-kms-egl redraws only what changed
      --wayland-compositor arg  wayland-vulkan: the compositor or the root 
                                surface: auto|on|off. auto takes the root 
                                surface under Impeller on an engine before 3.52
      --drm-modeset arg         DRM modeset API: auto|legacy|atomic
      --drm-allow-nonblock-modeset arg
                                Allow NONBLOCK | ALLOW_MODESET atomic commits: 
                                auto|yes|no
      --drm-primary-format arg  Primary plane format: 
                                auto|xrgb8888|xbgr8888|argb8888|abgr8888|rgb565
      --drm-overlay-planes arg  Use overlay planes: auto|yes|no
      --drm-explicit-sync arg   Use IN_FENCE_FD / OUT_FENCE_PTR on commits: 
                                auto|yes|no
      --drm-async-flip arg      Use DRM_MODE_PAGE_FLIP_ASYNC on flip-only 
                                commits: auto|yes|no
      --drm-stage-cursor arg    Stage the HW cursor into the compositor commit: 
                                auto|yes|no
      --drm-no-seat             Bypass libseat: open /dev/dri + input directly 
                                and self-acquire DRM master, skipping the 
                                foreground-VT guard (headless/SSH/kiosk; you 
                                must ensure nothing else holds the display)
      --input-transform arg     Per-device pointer transform (repeatable): 
                                "<device-name-substring>=<0|90|180|270>[,flip-x]
                                [,flip-y]"

 Lease options:
      --lease-device arg      wayland-leased-drm: which wp_drm_lease_device_v1 
                              to lease from when several are advertised (one 
                              per DRM node) -- a decimal index or a node path 
                              (/dev/dri/card1). Default: the sole device; 
                              ambiguous is fatal.
      --lease-name arg        drm-lease-manager: the lease to ask the AGL DRM 
                              lease manager for, <card>-<connector> (e.g. 
                              card0-HDMI-A-1). Required there. The socket 
                              directory is DLM_RUNTIME_PATH, else 
                              libdlmclient's default.
      --lease-connector arg   wayland-leased-drm: connector to request by name 
                              (e.g. HDMI-A-1). Default: the sole offer; several 
                              offers with no choice is fatal.
      --lease-on-revoke arg   wayland-leased-drm: what to do when the 
                              compositor revokes the lease (it does so on every 
                              VT switch away from it, not just on error). exit 
                              (default) = log the cause and exit non-zero so a 
                              supervisor restarts and renegotiates; gate = keep 
                              running with a frozen panel (debugging only, 
                              nothing recovers). reacquire is not implemented 
                              yet.
      --lease-timeout-ms arg  wayland-leased-drm: bound on the whole lease 
                              negotiation. Default 5000. The protocol lets a 
                              compositor defer the DRM fd until it regains DRM 
                              master, so this is what stops a VT-switched-away 
                              compositor hanging startup.
      --lease-input arg       wayland-leased-drm: whether to read input from 
                              raw evdev. A leased client has no wl_surface, so 
                              libinput on /dev/input/event* is its only input 
                              source, and it is ungrabbed -- on a host with a 
                              live Wayland session that duplicates every 
                              keystroke into this process and the session 
                              compositor. auto (default) = read evdev on an 
                              embedded target but disable it when a Wayland 
                              session is detected; on = always read evdev; off 
                              = never.
```

<!-- END CLI-REFERENCE -->

### Configuration reference (all options)

The table below lists every key the parser reads. It is generated from the
parser by [`scripts/gen_config_reference.py`](../../scripts/gen_config_reference.py)
(so it cannot drift). For runnable per-scenario configs see
[`docs/config-examples/`](../../docs/config-examples/); for an annotated all-keys
file see
[`docs/config-examples/reference.toml`](../../docs/config-examples/reference.toml).
"applies to": `agl`/`ivi` = that shell only; `drm`/`drm/sw` = those backends'
`[view.backend.drm]` table; `wayland` = Wayland backends; `security` = builds
with `BUILD_SECURITY_HARDENING=ON`; `all` = always.

<!-- BEGIN CONFIG-REFERENCE (generated by scripts/gen_config_reference.py) -->

| table | key | type | default | values | applies to |
|---|---|---|---|---|---|
| `[global]` | `app_id` | `string` | `homescreen` | `string` | all |
| `[global]` | `cursor_theme` | `string` | `—` | `string` | all |
| `[global]` | `debug_backend` | `bool` | `false` | `true\|false` | all |
| `[global]` | `disable_cursor` | `bool` | `false` | `true\|false` | all |
| `[global]` | `enable_mcp` | `bool` | `false` | `true\|false` | all |
| `[global]` | `mcp_allowed_tools` | `array<string>` | `all tools` | `array of tool names` | all |
| `[global]` | `memory_pressure` | `string` | `off` | `off\|auto\|psi\|meminfo` | all |
| `[global]` | `memory_pressure_available_percent` | `int` | `5` | `1..50` | all |
| `[global]` | `memory_pressure_stall_ms` | `int` | `150` | `1..window` | all |
| `[global]` | `memory_pressure_window_ms` | `int` | `2000` | `500..10000` | all |
| `[global]` | `msaa_samples` | `int` | `wayland-egl: 4 with BUILD_EGL_ENABLE_MULTISAMPLE, else 0; drm-kms-egl: 0` | `0\|2\|4\|8` | wayland-egl, drm-kms-egl |
| `[global]` | `wayland_event_mask` | `string` | `—` | `comma/space list` | wayland |
| `[sentry]` | `attachments` | `string` | `[]` | `array<path>` | all |
| `[sentry]` | `env` | `string` | `(built-in)` | `string` | all |
| `[sentry]` | `release` | `string` | `—` | `string` | all |
| `[sentry]` | `tags` | `string` | `{}` | `table<string,string>` | all |
| `[security]` | `cache_policy` | `string` | `off` | `off\|log\|purge\|disable\|exit\|abort` | security |
| `[security]` | `deny_attach` | `bool` | `false` | `true\|false` | security |
| `[security]` | `preload_policy` | `string` | `off` | `off\|log\|exit\|abort` | security |
| `[security]` | `preload_trusted_dirs` | `array<string>` | `[]` | `array<absolute path>` | security |
| `[security]` | `tracer_check_interval_ms` | `int` | `0` | `0 or 100..3600000` | security |
| `[security]` | `tracer_policy` | `string` | `off` | `off\|log\|exit\|abort` | security |
| `[[view]]` | `accessibility_features` | `int` | `0` | `int bitmask` | all |
| `[[view]]` | `bundle` | `string` | `(from -b)` | `path` | --config |
| `[[view]]` | `fullscreen` | `bool` | `false` | `true\|false` | all |
| `[[view]]` | `height` | `int` | `720` | `int` | all |
| `[[view]]` | `output_index` | `int` | `0` | `int` | all |
| `[[view]]` | `pixel_ratio` | `float` | `1.0` | `float` | all |
| `[[view]]` | `reference_dpi` | `float` | `—` | `positive float` | drm-kms-egl, drm-kms-vulkan |
| `[[view]]` | `width` | `int` | `1920` | `int` | all |
| `[view.args]` | `dart` | `array<string>` | `[]` | `array<string>` | all |
| `[view.args]` | `engine` | `array<string>` | `[]` | `array<string>` | all |
| `[view.shell]` | `surface_id` | `int` | `—` | `int` | ivi |
| `[view.shell]` | `type` | `string` | `auto` | `auto\|xdg\|agl\|ivi\|simple` | all |
| `[view.shell.window]` | `type` | `string` | `NORMAL` | `BG\|PANEL_TOP\|PANEL_BOTTOM\|PANEL_LEFT\|PANEL_RIGHT\|NORMAL` | agl |
| `[view.shell.window.activation_area]` | `height` | `int` | `view.height` | `int` | agl |
| `[view.shell.window.activation_area]` | `width` | `int` | `view.width` | `int` | agl |
| `[view.shell.window.activation_area]` | `x` | `int` | `0` | `int` | agl |
| `[view.shell.window.activation_area]` | `y` | `int` | `0` | `int` | agl |
| `[view.backend]` | `type` | `string` | `(env-aware)` | `wayland-egl\|wayland-vulkan\|drm-kms-egl\|drm-kms-vulkan\|software\|wayland-leased-drm[-egl\|-vulkan\|-software]\|drm-lease-manager[-egl\|-vulkan\|-software]` | all |
| `[view.backend.drm]` | `allow_nonblock_modeset` | `string` | `auto` | `auto\|yes\|no` | drm |
| `[view.backend.drm]` | `async_flip` | `string` | `auto` | `auto\|yes\|no` | drm |
| `[view.backend.drm]` | `compositor` | `string` | `auto` | `auto\|planes\|gl\|root` | drm |
| `[view.backend.drm]` | `connector` | `string` | `(rank-pick)` | `e.g. eDP-1, HDMI-A-1` | drm/sw |
| `[view.backend.drm]` | `device` | `string` | `(rank-pick)` | `/dev/dri/by-path/<path>-card or /dev/dri/cardN` | drm/sw |
| `[view.backend.drm]` | `explicit_sync` | `string` | `auto` | `auto\|yes\|no` | drm |
| `[view.backend.drm]` | `input_transforms` | `array<string>` | `[]` | `array<string>` | drm/sw |
| `[view.backend.drm]` | `mode` | `string` | `(preferred)` | `<W>x<H>@<R>` | drm/sw |
| `[view.backend.drm]` | `modeset` | `string` | `auto` | `auto\|legacy\|atomic` | drm |
| `[view.backend.drm]` | `no_seat` | `bool` | `false` | `true\|false` | drm/sw |
| `[view.backend.drm]` | `overlay_planes` | `string` | `auto` | `auto\|yes\|no` | drm |
| `[view.backend.drm]` | `pipeline_depth` | `int` | `1` | `1\|2` | drm |
| `[view.backend.drm]` | `primary_format` | `string` | `auto` | `auto\|xrgb8888\|xbgr8888\|argb8888\|abgr8888\|rgb565` | drm |
| `[view.backend.drm]` | `rotation` | `int` | `0` | `0\|90\|180\|270` | drm |
| `[view.backend.drm]` | `stage_cursor` | `string` | `auto` | `auto\|yes\|no` | drm |
| `[view.backend.lease]` | `connector` | `string` | `(sole offer)` | `e.g. HDMI-A-1` | leased |
| `[view.backend.lease]` | `device` | `string` | `(sole device)` | `index or /dev/dri/by-path/<path>-card or /dev/dri/cardN` | leased |
| `[view.backend.lease]` | `input` | `string` | `auto` | `auto\|on\|off` | leased |
| `[view.backend.lease]` | `name` | `string` | `(none)` | `<card>-<connector>, e.g. card0-HDMI-A-1` | dlm |
| `[view.backend.lease]` | `on_revoke` | `string` | `exit` | `exit\|gate` | leased |
| `[view.backend.lease]` | `timeout_ms` | `int` | `5000` | `> 0` | leased |
| `[view.backend.wayland]` | `compositor` | `string` | `auto` | `auto\|on\|off` | wayland-vulkan |
| `[view.output]` | `device` | `string` | `(the view's card)` | `/dev/dri/cardN or /dev/dri/by-path/<path>-card` | drm |
| `[view.output]` | `drm_connector` | `string` | `(none)` | `e.g. HDMI-A-1` | drm |
| `[view.output]` | `index` | `int` | `(none)` | `int` | all |
| `[view.output]` | `mode` | `string` | `(preferred)` | `<W>x<H>@<R>` | drm |
| `[view.output]` | `name` | `string` | `(primary)` | `e.g. DP-1, HDMI-A-1` | all |
| `[view.output]` | `on_disconnect` | `string` | `suspend` | `suspend\|teardown` | all |
| `[view.output]` | `output_id` | `string` | `(none)` | `role name from a udev rule` | drm |
| `[view.output]` | `preload` | `bool` | `false` | `true\|false` | all |
| `[view.output]` | `rotation` | `int` | `0` | `0\|90\|180\|270` | drm |
| `[view.output]` | `serial` | `string` | `(none)` | `EDID serial` | drm |
| `[view.output]` | `surface_id` | `int` | `(view surface_id + N)` | `positive 32-bit id` | wayland |
| `[view.output]` | `touch_device` | `string` | `(primary)` | `device-name substring` | all |
| `[view.output]` | `wl_name` | `string` | `(none)` | `e.g. DP-1` | wayland |
| `[view.output]` | `x` | `int` | `0` | `int (px)` | all |
| `[view.output]` | `y` | `int` | `0` | `int (px)` | all |
| `[view.engine]` | `merge_render_platform` | `bool` | `false` | `true\|false` | all |
| `[view.engine]` | `runtime_mode` | `string` | `debug` | `debug\|jit_release` | all |
| `[view.hud]` | `bg_alpha` | `float` | `0.75` | `float [0,1]` | all |
| `[view.hud]` | `corner` | `string` | `top-left` | `top-left\|top-right\|bottom-left\|bottom-right` | all |
| `[view.hud]` | `enable` | `bool` | `false` | `true\|false` | all |
| `[view.hud]` | `font_scale` | `float` | `1.0` | `float` | all |
| `[view.hud]` | `margin` | `float` | `12` | `float (px)` | all |
| `[view.hud]` | `text_color` | `string` | `#FFFFFF` | `#RRGGBB or #RRGGBBAA` | all |
| `[osgi]` | `framework_core` | `int` | `-1` | `-1 (unpinned) or 0…CPU_SETSIZE-1` | osgi |
| `[[osgi.bundles]]` | `bundle` | `string` | `—` | `path` | osgi |
| `[[osgi.bundles]]` | `cpu_core` | `int` | `-1` | `-1 (unpinned) or 0…CPU_SETSIZE-1` | osgi |
| `[[osgi.bundles]]` | `priority` | `string` | `normal` | `critical\|normal\|background` | osgi |
| `[[osgi.bundles]]` | `startup_timeout_ms` | `int` | `(policy default)` | `1…3600000` | osgi |
| `[[osgi.bundles]]` | `symbolic_name` | `string` | `—` | `string` | osgi |

<!-- END CONFIG-REFERENCE -->

### config.toml

Each bundle has a `config.toml` at its root (the `-b <bundle>` directory). A
master file passed with `--config <file>` may instead define several `[[view]]`
entries, each with its own `bundle`. Comments are allowed, an empty file is
valid, and CLI flags override the file.

The schema is grouped by table:

- `[global]` — process-level: `app_id`, cursor, `wayland_event_mask`,
  `debug_backend`, and the optional `[sentry]` table.
- `[[view]]` — one per view: geometry, plus
  - `[view.args]` — `engine` (→ engine/Dart VM command line) and `dart`
    (→ Dart `main()` args),
  - `[view.shell]` — `type`; for AGL, `[view.shell.window]` (role) and
    `[view.shell.window.activation_area]`; for ivi, `surface_id`,
  - `[view.backend]` — `type`; for DRM/software, the `[view.backend.drm]` knobs,
  - `[view.output]` — pin the view to a physical output by connector /
    `wl_output` name, place its display in the combined pointer space (`x`/`y`),
    and bind a touch panel (`touch_device`).

Every key (type, default, valid values, applies-to) is in the
[Configuration reference](#configuration-reference-all-options) above — that
table is generated from the parser. Runnable per-scenario files are in
[`docs/config-examples/`](../../docs/config-examples/); a single annotated
all-keys file is
[`docs/config-examples/reference.toml`](../../docs/config-examples/reference.toml);
a minimal default is in [`config.toml`](../../config.toml).

A minimal AGL background view:

```toml
[global]
app_id = 'homescreen'

[[view]]
width = 1920
height = 1080

  [view.shell]
  type = 'agl'
    [view.shell.window]
    type = 'BG'
      [view.shell.window.activation_area]
      x = 0
      y = 64
      width = 1920
      height = 1016

  [view.backend]
  type = 'wayland-egl'
```

### Multiple displays

Drive several displays from one process by launching one view per output — a
repeated `-b <bundle>` on the command line, or several `[[view]]` entries in a
`--config` master file — each pinned to a connector with `[view.output]`. On a
DRM card with two monitors:

```toml
[global]
app_id = 'homescreen'

[[view]]
bundle = '/usr/share/gallery'
  [view.backend]
  type = 'drm-kms-egl'
    [view.backend.drm]
    device = '/dev/dri/card1'
  [view.output]
  drm_connector = 'HDMI-A-1'
  x = 0            # position in the combined pointer space

[[view]]
bundle = '/usr/share/cluster'
  [view.backend]
  type = 'drm-kms-egl'
    [view.backend.drm]
    device = '/dev/dri/card1'
  [view.output]
  drm_connector = 'DP-1'
  x = 1920         # placed to the right of HDMI-A-1
```

The `x`/`y` values lay the displays out in a shared pointer space so the cursor
crosses between them as arranged, and a single cursor is shown on whichever
display the pointer is over. `touch_device` binds a touch panel (by libinput
device-name substring) to the view on its display.

The same keys work in each `[[view.output]]` of one view, on the DRM backends:
the additional outputs' views get the pointer and touch in their own
coordinates. An output with neither `x` nor `y` goes to the right of the ones
before it, so place every output or none. Touch from a panel no output names
goes to the first view. While an output is unplugged the pointer cannot go to
it, and the unplaced ones after it close up.

> Breaking change vs. earlier releases: the flat `[window_activation_area]`
> table, `view.window_type`, `view.shell`/`view.backend` strings, `view.vm_args`,
> and the `view.drm_*`/`view.ivi_surface_id` keys were replaced by the nested
> tables above (`[view.shell.window.activation_area]`, `[view.shell].type`,
> `[view.backend].type`, `[view.args].engine`/`dart`, `[view.backend.drm].*`,
> `[view.shell].surface_id`).

### Pixel ratio from the panel's density

`[view] pixel_ratio` is a fixed number, so the same app comes out physically
smaller on a smaller panel of the same resolution: on a 10.1" 1280x800 panel
everything is about 17% smaller than on a 12.1" one. `[view] reference_dpi`
(`--reference-dpi`) instead names the pixel density, in pixels per inch, that
counts as pixel ratio 1.0. The view then runs at the output's own density over
that one:

```
pixel ratio = output density / reference_dpi    (rounded to 0.01, kept in [0.25, 8])
output density = diagonal in pixels / diagonal in inches
```

The density comes from the output's mode and the physical size its connector
reports: the EDID size, or the panel driver's `.size` for a panel without
EDID. Taken along the diagonal, it does not depend on `--drm-rotation`. With a
12.1" panel as the reference:

```toml
[[view]]
reference_dpi = 124.7   # a 12.1" 1280x800 panel (261x163 mm): 1.0
                        # a 10.1" 1280x800 panel (217x136 mm): 1.2
```

The startup log names the result and where it came from:

```
[FlutterView] pixel ratio 1.20: output 1280x800 px, 217x136 mm (149.7 dpi), reference 124.7 dpi
```

- `pixel_ratio` and `reference_dpi` are two ways of setting the same thing,
  so across [layers](#parameter-loading-order) the later one wins: a
  `--reference-dpi` on the command line replaces a `pixel_ratio` from the
  bundle's `config.toml`, and a later `pixel_ratio` replaces an earlier
  `reference_dpi`. A layer that sets both keeps both, and `pixel_ratio` wins;
  `reference_dpi` is then not used, and the log says so.
- `reference_dpi` must be a positive, finite number. In TOML anything else is
  ignored with an error; on the command line it is fatal.
- An output whose reported size cannot give a density leaves the pixel ratio
  at 1.0, with a warning that says which case it is: no size (0 mm); an
  aspect ratio in place of a size (160x90 or 160x100 mm and the like, which
  some TVs and projectors put in their EDID); or a density above 600 dpi (40x30
  mm on a 1080p display, say). Some panels really are that dense -- a 0.7"
  1080p microdisplay is about 3000 dpi, a small 4K panel about 800 -- and get
  1.0 as well; set `pixel_ratio` for those.
- So does a backend that does not report the physical size at all, with its
  own warning. drm-kms-egl and drm-kms-vulkan report it; the other backends
  do not yet.
- The ratio is resolved from the view's primary output when the view starts,
  and again when that output is reconfigured -- a different display on the
  same connector can bring a different size -- always with the mode that goes
  with that size: a new extent is taken into account before drm-kms-egl
  adopts it. When the ratio changes, the view's window metrics are sent
  again, with the new extent if there is one. Additional `[[view.output]]`
  displays follow their own outputs.
- The app has to lay out within the smaller logical size a ratio above 1.0
  gives it (667x1067 logical pixels for 800x1280 at 1.2).

### Parameter loading order

Resolved per view; later layers override earlier ones key-by-key. Only
`[view.args]` (engine/dart) and unmatched CLI options are additive (appended):

1. built-in defaults (`config_common.h`)
2. the bundle's own `<bundle>/config.toml`
3. the `--config` master file's matching `[[view]]` entry (when given)
4. command-line flags — override everything, applied process-wide

### Env vars

CLI flags win; these fill only when the matching flag is absent. Empty string is
treated as unset.

| Env | Default | Effect |
|------|---------|--------|
| `HOMESCREEN_DRM_DEVICE` | *(rank-pick)* | `--drm-device` |
| `HOMESCREEN_DRM_CONNECTOR` | *(rank-pick)* | `--drm-connector` |
| `HOMESCREEN_DRM_MODE` | *(preferred)* | `--drm-mode` |
| `HOMESCREEN_DRM_COMPOSITOR` | `auto` | `--drm-compositor` |
| `HOMESCREEN_WAYLAND_COMPOSITOR` | `auto` | `--wayland-compositor` |
| `HOMESCREEN_DRM_MODESET` | `auto` | `--drm-modeset` |
| `HOMESCREEN_DRM_ALLOW_NONBLOCK_MODESET` | `auto` | `--drm-allow-nonblock-modeset` |
| `HOMESCREEN_DRM_PRIMARY_FORMAT` | `auto` | `--drm-primary-format` |
| `HOMESCREEN_DRM_OVERLAY_PLANES` | `auto` | `--drm-overlay-planes` |
| `HOMESCREEN_DRM_EXPLICIT_SYNC` | `auto` | `--drm-explicit-sync` |
| `HOMESCREEN_DRM_ASYNC_FLIP` | `auto` | `--drm-async-flip` |
| `HOMESCREEN_DRM_STAGE_CURSOR` | `auto` | `--drm-stage-cursor` |
| `HOMESCREEN_DRM_ROTATION` | `0` | `--drm-rotation` (rejected unless `0\|90\|180\|270`) |
| `HOMESCREEN_DRM_NO_SEAT` | *(unset)* | `--drm-no-seat`; truthy on `1`/`true`/`yes` |
| `HOMESCREEN_LEASE_DEVICE` | *(sole device)* | `--lease-device` |
| `HOMESCREEN_LEASE_CONNECTOR` | *(sole offer)* | `--lease-connector` |
| `HOMESCREEN_LEASE_ON_REVOKE` | `exit` | `--lease-on-revoke` |
| `HOMESCREEN_LEASE_TIMEOUT_MS` | `5000` | `--lease-timeout-ms` (must be `1..2^32-1`) |

---

### Key defaults

Resolved in `parse_config()` from `config_common.h` when a value is unset/zero:

| Key | Default | Constant |
|-----|---------|----------|
| `app_id` | `com.toyotaconnected.homescreen` | `kDefaultAppId` |
| view `width` | `1920` | `kDefaultViewWidth` |
| view `height` | `720` | `kDefaultViewHeight` |
| `pixel_ratio` | `1.0` | `kDefaultPixelRatio` |
| `window_type` | `BG` for the AGL shell, else `NORMAL` | — |
| activation area | full view extent when zero | — |
| per-bundle config filename | `config.toml` | `kViewConfigToml` |

---

## Diagnostics/Debug

- **Watch the layering.** Run with `IHS_LOG_LEVEL=debug` and read the
  `PrintConfig()` output to confirm which values survived. Warnings identify
  most soft failures: unrecognized DRM enum strings fall back to `auto`,
  out-of-range `timeout_ms` falls back to the default, and malformed
  `--input-transform` specs are skipped downstream in `DrmSeat`.
- **Fatal errors call `exit(EXIT_FAILURE)`** with a `critical` log line: a
  missing/malformed `--config` file, a `[[view]]` without a `bundle`, a bundle
  path that is not a directory, no views configured at all, or a flag given
  without its required argument. These happen before `App` is built, so a bad
  config never reaches the engine.
- **Unit tests** cover the layers directly in
  [`test/unit_test/configuration-test-case/`](../../test/unit_test/configuration-test-case/):
  `test_case_configuration.cc` (TOML parse + defaults),
  `test_case_configuration_getCliOverrides.cc` (CLI precedence), and
  `test_case_configuration_PrintConfig.cc`. Build with `-DBUILD_UNIT_TESTS=ON`
  and run via `ctest`. Fixture TOML files live in that directory's `files/`.

---

## References

- Top-level [README](../../README.md) — the generated CLI and
  `config.toml` reference tables, the `config.toml` schema walkthrough, and
  multi-display examples.
- [`docs/config-examples/`](../../docs/config-examples/README.md) — runnable
  per-scenario configs and an annotated all-keys `reference.toml`.
- [`docs/specs/ARCHITECTURE.md`](../../docs/specs/ARCHITECTURE.md) §3.5 —
  where configuration sits in the embedder.
- [`cmake/config_common.h.in`](../../cmake/config_common.h.in) — compile-time
  defaults and identifiers.
- [`shell/display/output.h`](../../shell/display/output.h) —
  `homescreen::OutputMatch`, the `[view.output]` binding type.
- [`backend/wayland_leased_drm/lease_client.h`](../../shell/backend/wayland_leased_drm/lease_client.h)
  — `LeaseConfig`, the semantics behind the `lease_*` keys.
- [tomlplusplus](https://github.com/marzer/tomlplusplus) — TOML parser
  (exceptions disabled). [cxxopts](https://github.com/jarro2783/cxxopts) — CLI parser.

---

## Known limitations

- **Feature-specific configuration is parsed in their respective subsystem classes**
  (`[watchdog]` and `[sentry]`) The module copies the raw TOML
  tables into the resolved `Config`; `Watchdog` and `CrashHandler` parse their
  keys at construction time. This satisfies separation of concerns but means
  validation errors in those tables are reported at runtime rather than at
  configuration parse time.
- **CLI flags are process-wide.** A single `-w` or `--height` clobbers every
  view's width or height; there is no per-view CLI flag syntax — use a master
  `--config` file with per-`[[view]]` overrides instead.
- **A later layer's `[[view.output]]` replaces rather than appends earlier output bindings.**
  When a master TOML or CLI layer overrides `[view.output]`,
  `additional_outputs` is cleared before repopulating; partial per-output
  overrides are not supported.
- **TOML has no value references.** Defaults that depend on view geometry
  (activation area, width/height when unset) are resolved in `parse_config()`
  after all layers have been applied, not in the TOML files themselves.
- **Fatal parse and validation errors call `exit()` directly.** Errors detected
  by `ParseArgcArgv()` or `parse_config()` terminate the process before `App`
  is constructed; there is no error-return path for callers to intercept.
