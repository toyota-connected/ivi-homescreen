# drm_lease_manager backend

Scans out on a lease from the [AGL DRM lease manager][dlm] (#1002).

The manager runs where the card is, for instance on a container host.  It
holds DRM master and serves each lease on a Unix socket.  A lease is one or
more connectors with their CRTCs and planes, as its config lists them.  This
backend asks for a lease by name through `libdlmclient`, then hands the fd to
the same adopted-fd `DrmDisplay` and renderer tiers as `wayland-leased-drm`.
There is no Wayland, no seat and no VT: the lease fd is all it needs.

Use it when homescreen drives a display itself under the manager, e.g. an IVI
or cluster container leased one output each.  When homescreen runs as a client
of a compositor that already has the display, it does not need this.

## Registry keys

| Key | Renderer | Build |
|---|---|---|
| `drm-lease-manager-vulkan` | Vulkan | `BUILD_BACKEND_DRM_KMS_VULKAN` |
| `drm-lease-manager-egl` | EGL/GBM | `BUILD_BACKEND_DRM_KMS_EGL` |
| `drm-lease-manager-software` | CPU, dumb buffers | `BUILD_BACKEND_SOFTWARE` + `BUILD_SOFTWARE_SINK_DRM` |

The bare name `drm-lease-manager` picks the first of those built, in that
order.  It never falls back to an unleased backend.

## Build

```
-DBUILD_BACKEND_DRM_LEASE_MANAGER=ON
```

plus at least one renderer stack.  It needs `libdlmclient` from pkg-config,
which the drm-lease-manager repo builds (meson; it needs libdrm and
tomlc99's `libtoml`).  It does not need Wayland.

## Config

```toml
[[view]]
  [view.backend]
  type = 'drm-lease-manager'

  [view.backend.lease]
  name = 'card0-HDMI-A-1'   # required
  # connector = 'HDMI-A-1'  # which of the lease's connectors, if it has several
  # on_revoke = 'exit'      # exit | gate
  # input = 'auto'          # auto | on | off
```

| Key | CLI | Env |
|---|---|---|
| `name` | `--lease-name` | `HOMESCREEN_LEASE_NAME` |
| `connector` | `--lease-connector` | `HOMESCREEN_LEASE_CONNECTOR` |
| `on_revoke` | `--lease-on-revoke` | `HOMESCREEN_LEASE_ON_REVOKE` |
| `input` | `--lease-input` | `HOMESCREEN_LEASE_INPUT` |

Leases are named `<card>-<connector>`.  `libdlmclient` looks for their sockets
in `$DLM_RUNTIME_PATH`, else its built-in directory (usually
`/var/run/drm-lease-manager`).  In a container, bind-mount that directory.

With no `connector`, the first connected connector in the lease is used, else
the first.

A lease that holds several connectors can drive each of them (#1008).  The
`[[view.output]]` entries after the first name the others by `drm_connector`;
each becomes view 1, 2, ... on its own leased CRTC, as on an unleased card.  One
the lease does not hold is refused at startup with a log line, and the rest
run.  A revoke stops them all.  drm-kms-vulkan needs `--drm-compositor planes`
for more than one view, as it does unleased.

## Startup failures

A lease that cannot be had stops startup with a non-zero exit and says why:

| Cause | Message |
|---|---|
| No `name` | lists the leases on offer |
| No sockets in the directory | no lease manager, and which directory was looked in |
| Lease not offered | the leases that are |
| `EACCES` | denied, by the manager or the directory's permissions |
| `connector` not in the lease | the connectors it has |

## Revocation

The manager does not say when it takes a lease back.  It does so when it hands
the lease to another client (`-t`) or exits.  The leased objects then go away
and DRM calls on them fail.  A monitor thread asks the kernel what the fd
still holds (`drmModeGetLease`) every 200 ms and latches the revoke when it is
nothing.  Then `on_revoke` applies:

- `exit` (default): log, and exit non-zero so a supervisor restarts it.
- `gate`: stop committing and keep running with a frozen panel.  For
  debugging only.

On a normal exit the lease is returned with `dlm_release_lease`.

## Input

As for `wayland-leased-drm`: input comes from libinput on
`/dev/input/event*`.  `auto` turns it off when a Wayland session is present,
so events are not read twice.

## Tests

- `test/unit_test/dlm_lease-test` uses a stand-in `libdlmclient`.  It covers
  the startup errors, the connector choice, revoke detection, and the release
  on teardown.  The revoke and release cases use a real lease on vkms and skip
  without vkms and DRM master.
- `test/unit_test/configuration-test-case`: the `[view.backend.lease]` keys
  and `--lease-*` flags.

By hand, on vkms with two connectors:

```
DLM_RUNTIME_PATH=$dir drm-lease-manager -t /dev/dri/cardN &
DLM_RUNTIME_PATH=$dir homescreen -b <bundle> \
    --backend=drm-lease-manager-vulkan --lease-name=cardN-Virtual-2
```

## Files

- `dlm_lease.{h,cc}`: the lease, its connector, and the revoke monitor.
  `libdlmclient` sits behind `dlm::Api` so tests can stand in their own.
- `../register_backends.cc`: `AcquireDlmLeaseOrExit`, the display factories
  and the registry keys.

[dlm]: https://git.automotivelinux.org/src/drm-lease-manager/
