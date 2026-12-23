# multi_view_test — multi-monitor single-engine integration test

Validates that **one** Flutter engine can drive **multiple** monitors — one
bundle → one engine → N views → N outputs. Run it to check your platform
supports single-engine multi-monitor.

## What it proves

- The app is multi-view (`runWidget` + a `View` per `FlutterView`).
- Every view shows a shared `tick` counter that lives in **one isolate**. If a
  single engine drives all monitors, every screen shows the **same tick value in
  lockstep**. Divergent values would mean separate engines (that would be case
  A, and the test fails).
- Each view shows its own `VIEW n` label and a distinct background color, so
  the outputs are visibly distinct views.

## Build the bundle

Like the other integration apps (see `../scroll_bench/README.md`), built with
the workspace Flutter toolchain / `emb_cli`:

```sh
source <workspace>/setup_env.sh
emb bundle --build --mode release -a test/integration/multi_view_test \
    -o test/integration/multi_view_test/bundle
```

Drop `--mode release` for a debug (JIT) bundle; add `--arch arm64` to
cross-build. The app uses Flutter's multi-view API — build against an engine
that supports it.

## Run

Single engine to two outputs on one card. The harness writes a config
(one `[[view]]` with two `[[view.output]]`) into a throwaway copy of the bundle.

Real hardware (two monitors on one card):

```sh
HOMESCREEN=cmake-build-debug-clang/shell/homescreen \
BUNDLE=test/integration/multi_view_test/bundle \
DRM_DEVICE=/dev/dri/card1 CONNECTOR_A=HDMI-A-1 CONNECTOR_B=DP-1 \
COUNT_FLIPS=1 CAPTURE=1 \
  test/multi_view_single_engine.sh
```

Portable / CI (no second monitor) via virtual KMS:

```sh
sudo third_party/drm-cxx/scripts/vkms_dual.sh up
HOMESCREEN=... BUNDLE=... DRM_DEVICE=/dev/dri/cardN \
CONNECTOR_A=<vkms-conn-1> CONNECTOR_B=<vkms-conn-2> SOFTWARE_RENDER=1 \
  test/multi_view_single_engine.sh
```

On Wayland (wayland-egl, or wayland-vulkan with `BACKEND=wayland-vulkan`), a
private headless weston with a second output added by a test module
(`weston_module/second_output.c`, built by the harness against the installed
libweston):

```sh
HOMESCREEN=... BUNDLE=... test/multi_view_wayland.sh
BACKEND=wayland-vulkan HOMESCREEN=... BUNDLE=... test/multi_view_wayland.sh
```

It asserts one engine, a successful `AddView` for view 1, a display of its own
per view, frames committed on both `wl_surface`s, no error/critical logs and a
clean exit on SIGTERM. It does not assert where the compositor puts the
windows: weston's desktop-shell moves a fullscreen window to the default
output on its second commit, and kiosk-shell places windows by app_id.

`--hotplug` also unplugs headless-2 while the shell runs and plugs it back in
(the module flips the head's connection status, as the DRM backend does on a
hotplug uevent), and asserts view 1 is removed with it, added back when it
returns, and that the new surface presents.

`--focus` also gives weston a keyboard seat (the module's `focus-test`) and
moves its focus to each window in turn and then away from both, once a
second, and asserts each view is told it gained and lost focus more than
once. The app logs each `didChangeViewFocus`.

`--seats` also gives weston two seats, `seat-a` and `seat-b`, each with a
pointer, a keyboard and a touch, and drives both at once on the first window,
one step every `SEATS_MS` (500): the pointers press, move and release, the
touches go down and up, the keyboards press and release `KEY_A`, then
`seat-b` goes with its pointer still over the window. It asserts each seat's
pointer and contact reach the app as its own device (0 and 65536), both down
at the same time, `KEY_A` as one down and one up, and `seat-b`'s pointer
removed with its seat. The app logs each pointer and key event when
`MULTI_VIEW_INPUT_LOG` is set. A pointer line ends with the event's position
in its view, in logical pixels:

```
multi_view_test input view 1 touch device 65536 down at 52,60
```

That is what shows a touch landing in the right place on a view with no
markers to look at, such as a rotated additional `[[view.output]]` with a
`touch_device`: tap each corner and read the positions against the view's
size.

`weston_module/ivi_place.c` is a minimal ivi-shell controller for running on
a board: it puts each ivi surface id on the output `IVI_PLACE` names
(`IVI_PLACE="20000000:DSI-2,20000001:HDMI-A-2"`, loaded with
`weston --shell=ivi --modules=...`), and re-attaches a layer when its output
returns. Build it against the headers of the weston that loads it; the ivi
layout API is checked by size.

The DRM harness asserts: both connectors came up under one engine, no second
(discrete) engine started, no error/critical logs, each view is on a display of
its own (the app prints and shows every view's display; a view whose display
was never published reports `THREW`), and — with `COUNT_FLIPS=1` — that both
CRTCs are presenting. `CAPTURE=1` dumps a PNG per output (`IVI_DRM_CAPTURE` +
`SIGUSR1`), `-view<N>` for each added view, for pixel evidence.

## Requirements

The single-engine multi-output path lives under `BUILD_COMPOSITOR=ON`; build the
shell with that flag. With it off, the DRM backend renders a single output only
and the second view will not appear, and wayland-egl and wayland-vulkan leave
additional outputs out with an error.
