<div align="center">

<!-- template:in
# ${package_name}
${package_description}
 /template:in -->
<!-- template:out -->
# ivi-homescreen
Flutter embedder for Embedded Linux (C++)
<!-- /template:out -->

<!-- Badges -->

<!-- template:in
[![License: MPL 2.0](https://img.shields.io/badge/License-MPL_2.0-brightgreen.svg)](LICENSE)
[![build](https://github.com/${github_username}/${repo_name}/actions/workflows/package.yaml/badge.svg)](https://github.com/${github_username}/${repo_name}/actions/workflows/package.yaml)
[![example](https://github.com/${github_username}/${repo_name}/actions/workflows/example.yaml/badge.svg)](https://github.com/${github_username}/${repo_name}/actions/workflows/example.yaml)
[![stars](https://img.shields.io/github/stars/${github_username}/${repo_name}.svg)](https://github.com/${github_username}/${repo_name}/stargazers)
 /template:in -->
<!-- template:out -->
[![License: Apache 2.0](https://img.shields.io/badge/License-Apache_2.0-brightgreen.svg)](LICENSE)
[![build](https://github.com/toyota-connected/ivi-homescreen/actions/workflows/oss-ivi-homescreen.yml/badge.svg)](https://github.com/toyota-connected/ivi-homescreen/actions/workflows/oss-ivi-homescreen.yml)
[![docs](https://readthedocs.org/projects/ivi-homescreen/badge/?version=latest)](https://ivi-homescreen.readthedocs.io/en/latest/?badge=latest)
[![stars](https://img.shields.io/github/stars/toyota-connected/ivi-homescreen.svg)](https://github.com/toyota-connected/ivi-homescreen/stargazers)
[![Discord](https://img.shields.io/discord/1259897607531003945?style=plastic&logo=discord&label=Discord&color=%239656ce)
](https://discord.gg/V5uWD9fvws)
<!-- /template:out -->
</div>


### Use cases
- **Industrial deployments**: built for embedded environments requiring robustness and reliability (eg. automotive)
- **Consumer electronics**: embedded devices in consumer applications
- **Research and prototyping**: for experimental projects and proof-of-concept implementations


## Features
- Supports major desktop/embedded Linux platforms
    - **Yocto** master/Wrynose/Scarthgap/Kirkstone/Dunfell
    - **Ubuntu** 20.04, 22.04, 24.04
    - **Fedora** 42, 43, 44
    - **RaspberryPi OS** Bookworm, Trixie
- **Multiple backends**: any subset compiled in, one chosen at runtime <- [docs](shell/backend/README.md)
  - **Wayland**: EGL or Vulkan, with `xdg`, `agl`, `ivi` and RDK `simple` shell roles <- [docs](docs/specs/ARCHITECTURE.md#442-wayland-integration-and-compositor-protocol-shells)
  - **DRM/KMS**: EGL or Vulkan, direct scanout with no compositor <- [EGL](shell/backend/drm_kms_egl/README.md), [Vulkan](shell/backend/drm_kms_vulkan/README.md)
  - **Wayland leased DRM**: owns one connector leased from a running compositor (drm-lease-v1), e.g. a cluster panel beside an IVI compositor <- [docs](shell/backend/wayland_leased_drm/README.md)
  - **Headless**: EGL or Vulkan with no display, frames handed out as dma-buf to an encoder, WebRTC or an external consumer <- [EGL](shell/backend/headless_egl/README.md), [Vulkan](shell/backend/headless_vulkan/README.md)
  - **Software**: CPU rendering for CI and GPU-less boards; fbdev, DRM dumb buffer, PAM goldens or V4L2 encode <- [docs](shell/backend/software/README.md)
- **Multi-display**: multiple views across multiple outputs from one process; outputs matched by udev role name, EDID serial or connector, with hotplug <- [docs](shell/display/README.md)
- **Input**: libinput on DRM, Wayland seats otherwise; touch, keyboard, pointer routing across displays <- [docs](shell/input/README.md)
- **Configuration**: CLI flags layered over `config.toml` <- [docs](shell/configuration/README.md)
- **`PlatformView` framework and compositor** <- [docs](docs/specs/ARCHITECTURE.md#51-compositor-mode-and-platform-views)
  - Interleaves plugin-owned native surfaces with Flutter-rendered layers
  - Shared memory, zero-copy dma-buf import, or direct KMS overlay-plane scanout, with explicit sync <- [docs](docs/PLATFORM_VIEW_NEGOTIATION.md)
  - First party camera & video player plugins available at [`ivi-homescreen-plugins`](https://github.com/toyota-connected/ivi-homescreen-plugins/)
- **Accessibility** (optional): Flutter semantics for every running application, mirrored into an in-process tree that feeds the consumers below <- [docs](docs/specs/ARCHITECTURE.md#63-accessibility)
  - **AccessKit** (optional): exposes every application to screen readers over AT-SPI
  - **MCP** (optional): lets an agent (LLM, test harness) read and drive the UI over the Model Context Protocol <- [security](docs/mcp-security.md), [remote access](docs/mcp-remote-access.md)
    - Generic verbs over the semantics tree (`ui_query`, `ui_tap`, `ui_set_text`, `ui_scroll_to`, `ui_tap_at`); no app changes needed
    - Typed tools an app declares from Dart via [`ihs_mcp_app_tools`](packages/ihs_mcp_app_tools/README.md)
    - Off unless enabled at build time and at runtime; Unix socket only, peer-credential checked
    - [Cockpit demo](examples/cockpit_demo/README.md) for driving the shell from an LLM
- **OSGi multi-bundle framework** (optional): several Flutter bundles in one process with an OSGi lifecycle, priority-ordered startup and a shared service registry
- **Location service**: gpsd, geoclue or a replayed gpsd capture, optionally fused through a constant-velocity or CTRV Kalman filter; poll or subscribe from C or Dart FFI <- [docs](shared/src/location/README.md)
- **Debug HUD**: Dear ImGui overlay with frame stats and each platform view's present path <- [docs](shell/backend/hud/README.md)
- **Frame profiling**: frame timing and motion-to-photon latency <- [docs](shell/profiling/README.md)
- **Watchdog** (optional): with optional SystemD support <- [docs](shell/watchdog/README.md)
- **Sentry-based crash handler** (optional) <- [docs](shell/crash_handler/README.md)
- **Security hardening** (optional): tracer, injected library and cache tampering detection <- [docs](shell/security/README.md)
- **Logging/tracing**: with optional DLT support <- [docs](shell/logging/README.md), [DLT docs](shared/README.md#dlt-sink)
- **C Plugin ABI**: logging, tracing, platform views, semantics, MCP and location for out-of-tree plugins <- [docs](shared/README.md), [ABI contract](docs/PLUGIN_ABI.md)
- **Fuzzing**: coverage-guided fuzz targets for the surfaces that parse external input <- [docs](test/fuzz/README.md)

---

## 📚 Documentation

The documentation is organized around the system architecture and the
subsystems that implement it:

- [Read the documentation on Read the Docs](https://ivi-homescreen.readthedocs.io/en/latest/)
- [Building and running](docs/BUILDING.md)
- [Deploying in a product image](docs/deployment/README.md)
- [Architecture document](docs/specs/ARCHITECTURE.md)
- [Plugin ABI](docs/PLUGIN_ABI.md)
- [Subsystem documentation](docs/specs/ARCHITECTURE.md#4-features)

---

## 🔮 Quick start

[Install `emb`](https://github.com/toyota-connected/emb_cli#install), then build
for the host:

```bash
git clone --recurse-submodules https://github.com/toyota-connected/ivi-homescreen.git
cd ivi-homescreen
emb cross . --target local --build
```

or cross-build for a board, for example a Raspberry Pi 5 on Trixie:

```bash
emb cross . --target rpi5-trixie --build --backend drm-kms-vulkan
```

`emb` installs the host dependencies and fetches the sysroot.  Then
[make a bundle](https://github.com/toyota-connected/emb_cli#emb-bundle) from
your Flutter app and run it:

```bash
homescreen -b <bundle> --backend drm-kms-vulkan
```

Plugins, building with CMake directly, build options and the bundle layout are
in [docs/BUILDING.md](docs/BUILDING.md).  Every CLI flag and `config.toml` key
is in the [configuration reference](shell/configuration/README.md).

---

## 🤝 Contributing

Bug reports, board bring-up reports and PRs are welcome.  See
[CONTRIBUTING.md](CONTRIBUTING.md); PRs target `v3.0`.  Questions go to
[Discord](https://discord.gg/V5uWD9fvws), and security problems to
[SECURITY.md](SECURITY.md).

---

## 📄 License

This project is licensed under the Apache License 2.0 - see the [LICENSE](LICENSE) file for details.

The third-party code it builds in is under MIT, BSD-3-Clause, BSL-1.0, HPND
and Apache-2.0 licenses.  The build writes their license text to
`THIRD_PARTY_NOTICES`, and the packages install it with `LICENSE` in
`share/doc/homescreen/`.  The release SBOM lists each component with its
license, as CycloneDX (`homescreen.cdx.json`) and as SPDX
(`homescreen.spdx.json`).

## Contributors 🧑‍💻💙📝

This package is developed/maintained by the following people

<!-- template:in
![contributors badge](https://readme-contribs.as93.net/contributors/${github_username}/${repo_name}?textColor=888888)
 /template:in -->
<!-- template:out -->
![contributors badge](https://readme-contribs.as93.net/contributors/toyota-connected/ivi-homescreen?textColor=888888)
<!-- /template:out -->
