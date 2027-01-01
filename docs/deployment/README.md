# Deploying ivi-homescreen

What a product image has to add around the shell: a service that restarts it,
file ownership, a sandbox, and a record of what was built. Start from one of
the sample units in this directory, and adapt the user, groups and paths.

| Unit | For |
|---|---|
| [`homescreen-wayland.service`](homescreen-wayland.service) | The Wayland backends, under a compositor |
| [`homescreen-drm.service`](homescreen-drm.service) | `drm-kms-egl` and `drm-kms-vulkan`, which own the display |

Keep the two profiles apart. The Wayland one needs the GPU's render node and the
compositor's socket. The DRM one also gets the display and input devices, through
`seatd`.

Both were run with their EGL and Vulkan backends on an RK3588 board with systemd
259: as an unprivileged user without capabilities, through a stop, a `kill -9`, a
compositor restart and a console switch. Other GPUs and plugins may need more
devices.

## Restart

The shell does not reconnect or reset the GPU. It exits, and the service manager
has to start it again.

| Event | What the shell does |
|---|---|
| `SIGTERM`, `SIGINT` or `SIGHUP` | Cleans up and exits with 0 |
| No compositor at startup | Exits with 255 |
| Compositor gone | Exits with 1 |
| Compositor silent at startup | Exits with 1 after 5 s |
| Flip or GPU fence stalled | Exits with 1 after about 5 s |
| Cleanup stuck after a stop | Exits with 1 after 10 s (`IVI_SHUTDOWN_TIMEOUT_MS`) |
| Watchdog timeout | Aborts (`SIGABRT`) |

- `Restart=on-failure` covers all of these except a requested stop.
- `StartLimitBurst` and `StartLimitIntervalSec` end a restart loop. Decide what
  the product does then: `OnFailure=` can start a fallback, and a GPU that stalls
  again after every restart may need a reboot.
- Keep `TimeoutStopSec` above the 10 s cleanup limit, or systemd kills the shell
  before it can restore the console.
- Allow for the compositor's own start and restart time in the limits. Each start
  without a compositor counts as a failure.

### Watchdog

With `BUILD_WATCHDOG=ON` and `BUILD_SYSTEMD_WATCHDOG=ON`, add:

```ini
[Service]
Type=notify
WatchdogSec=10
```

Set both or neither. The shell sends `READY=1` only when `WatchdogSec` is set, so
`Type=notify` alone ends in a start timeout. `READY=1` is sent before the first
frame, so it does not mean that the screen shows anything.

## Weston on a Raspberry Pi 4

Set `WESTON_FORCE_RENDERER=1` in Weston's environment:

```ini
[Service]
Environment=WESTON_FORCE_RENDERER=1
```

Without it, moving pictures can jump back and forth between old frames. The
display of a Pi 4 has no IOMMU and reads contiguous memory only. Weston may put
the shell's window straight on a display plane, and the display then reads a copy
of a buffer that is never updated. Neither Weston nor the shell sees an error.
With the setting, Weston draws every window itself, which costs GPU time.

The Wayland backends log a warning at startup on such a display, whether or not
the setting is in place, since a client cannot see it. The DRM backends are not
affected, and neither is a Pi 5.

## Files

| Path | Owner and mode | Why |
|---|---|---|
| Shell, engine, plugins, bundle | `root`, not writable by others, on a read-only file system | Whoever can write them runs code as the shell |
| `/etc/homescreen/config.toml` and its directory | `root`, not writable by others | It sets the bundle, the backend and the `[security]` table |
| `/var/cache/homescreen` | The shell's user, `0700` | Shader cache (`IVI_CACHE_PATH`) |
| `/var/lib/homescreen` | The shell's user, `0700` | Other state (`XDG_CONFIG_HOME`) |

The sample units create the last two. Give each shell its own cache directory. A
shader cache can also be [shipped read-only](../../shell/security/README.md#a-cache-shipped-read-only).

## Sandbox

- **Devices:** `DevicePolicy=closed` with one render node. Check its name with
  `ls -l /dev/dri`. Some GPU drivers use other nodes, and `drm-kms-vulkan` may
  need [`/dev/dma_heap`](../../shell/backend/drm_kms_vulkan/README.md#board-setup).
  Plugins such as camera, audio and video decoding need theirs added too.
- **Without `seatd`:** the DRM profile then has to open the card, input and
  console devices itself, which needs far wider rights. Prefer `seatd`.
- **Real time:** `RestrictRealtime=yes` blocks `IVI_DRM_RT=1`. Use
  `CPUSchedulingPolicy=` in the unit, see
  [Scheduling a DRM/KMS shell](../drm-kms-scheduling.md).
- **Network:** drop `AF_INET` and `AF_INET6` if no app or plugin uses it.
- **`MemoryDenyWriteExecute`** is left out, as GPU drivers may generate code at
  run time. Test it on the target before adding it.

`systemd-analyze security <unit>` lists what is still open.

## Build settings

Set these explicitly in the image recipe, also where the default is what you
want, so that a changed default shows up as a diff.

| Option | Production |
|---|---|
| `BUILD_MCP` | `OFF`. It lets a client read and drive every view, see [MCP security](../mcp-security.md) |
| `BUILD_SECURITY_HARDENING` and the `SECURITY_*` floors | `ON`, with floors the config file cannot lower, see [Security hardening](../../shell/security/README.md) |
| `BUILD_WATCHDOG`, `BUILD_SYSTEMD_WATCHDOG` | `ON`, with the unit settings above |

Run the security checks with the `log` policy first. With `exit`, a false alarm
at startup becomes a restart loop.

## Build records

Keep these with each image:

- **Sources:** the commit, and `git submodule status --recursive`.
- **Options:** `CMakeCache.txt`.
- **Engine and app:** the Flutter version and the SHA-256 of `libflutter_engine.so`
  and `libapp.so`.
- **Third-party software:** `THIRD_PARTY_NOTICES`.
- **Wayland bindings:** `wayland-codegen.txt`, below.

### Wayland code generator

A cross-build runs the `wayland-cxx-scanner` it finds on the host. The submodule
does not say which one that is. Every build with a Wayland backend writes
`wayland-codegen.txt` to the top of the build tree, with the SHA-256 of the
scanner, of each protocol XML and of each generated header.

The `xml` and `header` lines carry no paths, so two builds can be compared:

```sh
diff <(grep -v ^scanner native/wayland-codegen.txt) \
     <(grep -v ^scanner cross/wayland-codegen.txt)
```

Headers that differ where the XML matches point to different scanners or options.

To pin the host scanner, pass its SHA-256 as `IVI_WL_SCANNER_SHA256`. Configure
then fails if another one is found.

## Before shipping

Check the image, not the recipe:

1. `systemctl show homescreen-drm` has the sandbox and restart settings you expect.
2. `systemctl stop` ends within a second or so and the console works again.
3. `kill -9` of the shell, and of the compositor, brings the screen back.
4. For DRM, a console switch away and back resumes drawing.
5. Files under the bundle and `/etc/homescreen` cannot be written as the shell's user.
