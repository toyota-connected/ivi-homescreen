# Building and running ivi-homescreen

`emb` is the recommended way to build: it installs host dependencies, fetches
a sysroot for cross targets and builds every backend you ask for.  The
[README](../README.md) has the short version.  This page covers
plugins, building with CMake directly, build options and the bundle layout.

## Build with plugins

To include first-party out-of-tree plugins available via [`ivi-homescreen-plugins`](https://github.com/toyota-connected/ivi-homescreen-plugins), clone the repository in a sibling folder and configure the necessary CMake variables:

```bash
cd ..
git clone https://github.com/toyota-connected/ivi-homescreen-plugins
cd ivi-homescreen

cmake -S . -B build \
-DDISABLE_PLUGINS=OFF \
-DPLUGINS_DIR=../ivi-homescreen-plugins
```

Alternatively, create an extended `emb` config that configures the plugin inclusion:

```yaml
cross:
  targets:
    rpi5-bookworm:
      extends: '../ivi-homescreen#rpi5-bookworm'   # ← project target (→ board)
      defines: { DISABLE_PLUGINS: 'OFF', PLUGINS_DIR: '../ivi-homescreen-plugins/plugins' }
      sysroot: { dev_packages: [ libnl-3-dev ] }
```

Then run the `emb cross` command again to build the project with the plugins included.

More info in `emb_cli` docs: https://github.com/toyota-connected/emb_cli#layered-manifests-extends-board--project--app

## Building without emb

### GCC/libstdc++ Build

Without plugins:

```bash
git clone --recurse-submodules -j8 https://github.com/toyota-connected/ivi-homescreen.git
mkdir build && cd build
cmake ../ivi-homescreen -DCMAKE_STAGING_PREFIX=`pwd`/out/usr/local
make install -j
```

With plugins:

```bash
git clone --recurse-submodules -j8 https://github.com/toyota-connected/ivi-homescreen.git
git clone https://github.com/toyota-connected/ivi-homescreen-plugins.git
mkdir build && cd build
cmake ../ivi-homescreen -DCMAKE_STAGING_PREFIX=`pwd`/out/usr/local -DPLUGINS_DIR=`pwd`/ivi-homescreen-plugins
make install -j
```

### Clang/libc++ Build

clang 14 and later build against libc++, except into a sysroot that has no
libc++ headers (`<sysroot>/usr/include/c++/v1`), such as the flatpak SDK, which
gets libstdc++. `-DIVI_CLANG_STDLIB=libc++` or `libstdc++` overrides the choice.

Toolchain setup:

```bash
wget https://apt.llvm.org/llvm.sh
chmod +x llvm.sh
sudo ./llvm.sh 19
sudo apt-get install -y libc++-19-dev libc++abi-19-dev libunwind-dev
```

Without plugins:

```bash
git clone --recurse-submodules -j8 https://github.com/toyota-connected/ivi-homescreen.git
mkdir build && cd build
CC=/usr/bin/clang CXX=/usr/bin/clang++ cmake ../ivi-homescreen -DCMAKE_STAGING_PREFIX=`pwd`/out/usr/local
make install -j
```

With plugins:

```bash
git clone --recurse-submodules -j8 https://github.com/toyota-connected/ivi-homescreen.git
git clone https://github.com/toyota-connected/ivi-homescreen-plugins.git
mkdir build && cd build
CC=/usr/bin/clang CXX=/usr/bin/clang++ cmake ../ivi-homescreen -DCMAKE_STAGING_PREFIX=`pwd`/out/usr/local -DPLUGINS_DIR=`pwd`/ivi-homescreen-plugins
make install -j
```

## Install prefix

Path prefix used to determine required files is determined at build.

For desktop `CMAKE_INSTALL_PREFIX` defaults to `/usr/local`
For target Yocto builds `CMAKE_INSTALL_PREFIX` defaults to `/usr`

## CMake build options

Below are some of the flags available for configuring the CMake build. Please note the most detailed & up-to-date documentation can be found via [`ARCHITECTURE.md`](specs/ARCHITECTURE.md).

`ENABLE_XDG_CLIENT` - Enable XDG Client. Defaults to ON

`ENABLE_AGL_SHELL_CLIENT` - Enable AGL Client. Defaults to OFF

`ENABLE_IVI_SHELL_CLIENT` - Enable ivi-shell Client. Defaults to OFF

`ENABLE_SIMPLE_SHELL_CLIENT` - Enable RDK/Westeros simple_shell Client. Defaults to OFF

`BUILD_BACKEND_WAYLAND_LEASED_DRM` - Build the Wayland leased-DRM backend (drm-lease-v1). Must be paired with a renderer tier - see the [build matrix](../shell/backend/README.md#build-matrix). Defaults to OFF

`ENABLE_LTO` - Enable Link Time Optimization. Defaults to OFF

`ENABLE_DLT` - Enable DLT logging. Defaults to OFF

`BUILD_BACKEND_WAYLAND_EGL` - Build Backend for EGL. Defaults to ON

`BUILD_EGL_TRANSPARENCY` - Build with EGL Transparency Enabled. Defaults to ON

`BUILD_EGL_ENABLE_3D` - Build with EGL Stencil, Depth, and Stencil config Enabled. Defaults to ON

`BUILD_EGL_ENABLE_MULTISAMPLE` - Default `--msaa-samples` to 4 instead of 0 (Wayland EGL). Defaults to OFF

`BUILD_BACKEND_WAYLAND_VULKAN` - Build Backend for Vulkan. Declared (default ON) only when `BUILD_BACKEND_WAYLAND_EGL=OFF`; can still be set explicitly alongside EGL

`BUILD_COMPOSITOR` - Enable the `FlutterCompositor` backing-store API so platform-view layers can be interleaved with Flutter UI. See [Compositor Mode and Platform Views](specs/ARCHITECTURE.md#51-compositor-mode-and-platform-views). Defaults to OFF.

`BUILD_COMPOSITOR_DMABUF_EXPORT` - When the Vulkan backend is active and `BUILD_COMPOSITOR=ON`, export each `VulkanBackingStore`'s memory as a DMA-BUF fd so plugins can import it zero-copy (requires `VK_KHR_external_memory_fd` at runtime; silently falls back to a plain allocation if unavailable). Defaults to OFF.

`DEBUG_PLATFORM_MESSAGES` - Dump Platform Channel Messages. Defaults to OFF

`BUILD_CRASH_HANDLER` - Build Sentry IO Crash Handler Support. Defaults to OFF

`BUILD_DOCS` - Builds Docs. Defaults to OFF

`BUILD_UNIT_TESTS` - Build Unit Tests. Defaults to OFF

`UNIT_TEST_SAVE_GOLDENS` - Update test goldens. Defaults to OFF

`EXE_OUTPUT_NAME` - Set executable output name. Defaults to `homescreen`

`DISABLE_PLUGINS` - Disables all plugins located in the plugins folder. Defaults to OFF

`BUILD_PLUGIN_AUDIOPLAYERS_LINUX` - Include Audioplayers Linux plugin. Defaults to OFF

`BUILD_PLUGIN_CAMERA` - Include Camera plugin. Defaults to OFF

`BUILD_PLUGIN_DESKTOP_WINDOW_LINUX` - Includes Desktop Window Linux Plugin. Defaults to OFF

`BUILD_PLUGIN_FILE_SELECTOR` - Include File Selector plugin. Defaults to OFF

`BUILD_PLUGIN_GO_ROUTER` - Includes Go Router Plugin. Defaults to ON

`BUILD_PLUGIN_GOOGLE_SIGN_IN` - Include Google Sign In manager. Defaults to OFF

`BUILD_PLUGIN_INTEGRATION_TEST` - Included Flutter Integration Test support. Defaults to OFF

`BUILD_PLUGIN_PDF` - Include PDF plugin. Defaults to OFF

`BUILD_PLUGIN_SECURE_STORAGE` - Includes Flutter Secure Storage. Defaults to OFF

`BUILD_PLUGIN_URL_LAUNCHER` - Includes URL Launcher Plugin. Defaults to OFF

`BUILD_PLUGIN_VIDEO_PLAYER_LINUX` - Include Video Player plugin. Defaults to OFF

`BUILD_PLUGIN_FILAMENT_VIEW` - Include Filament View plugin. Defaults to OFF

`BUILD_PLUGIN_LAYER_PLAYGROUND_VIEW` - Include Layer Playground View plugin. Defaults to OFF

`BUILD_PLUGIN_NAV_RENDER_VIEW` - Include Navigation Render View plugin. Defaults to OFF

`BUILD_PLUGIN_WEBIVEW_FLUTTER_VIEW` - Includes WebView View Plugin. Defaults to OFF

`BUILD_WATCHDOG` - Build Watchdog support. Monitors main and render threads for hangs and aborts on timeout. Defaults to OFF

`BUILD_SYSTEMD_WATCHDOG` - Integrate with systemd watchdog (sd_notify). Requires `BUILD_WATCHDOG=ON` and a systemd-enabled Linux distro. Defaults to OFF

Each `BUILD_BACKEND_*` option gates whether that backend is compiled in; any
subset may be enabled together and the active one is chosen at runtime (see
[Backend Support](../shell/backend/README.md)).

## Build as .deb package

```bash
make package -j
sudo apt install ./ivi-homescreen-1.0.0-Release-beta-Linux-x86_64.deb
```

## Bundle layout

A bundle (`-b`) directory has this structure:

```
Flutter Application

.desktop-homescreen/
├── data
│ ├── flutter_assets
│ │   └── ... 
│ └── icudtl.dat
├── default_config.json (optional)
└── lib
    ├── libapp.so
    └── libflutter_engine.so
```

Running the bundle above would be:

```bash
homescreen -b `pwd`/.desktop-homescreen
```

If an override file is not present, it gets loaded from a default location.

### `icudtl.dat`

Bundle Override

> `{bundle path}/data/icudtl.dat`

Yocto Default

> `/usr/share/flutter/icudtl.dat`

Desktop Default

> `/usr/local/share/flutter/icudtl.dat`

### `libflutter_engine.so`

Bundle Override

> `{bundle path}/lib/libflutter_engine.so`

Yocto/Desktop Default - https://tldp.org/HOWTO/Program-Library-HOWTO/shared-libraries.html

## NVIDIA GL errors

Running EGL backend on a Lenovo Thinkpad with NVidia drivers may generate many GL runtime errors.
This should resolve it:

```bash
export __EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/50_mesa.json
```
