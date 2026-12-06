#
# Copyright 2026 Toyota Connected North America
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# ihs_shared: the C-ABI shared library that fronts logging, tracing,
# platform-view surface negotiation, and config read-back for out-of-tree
# Dart FFI plugins. See docs/PLUGIN_ABI.md for the boundary contract.
#
# Shared-only, on purpose: a static copy in both the shell and a plugin would
# give the process two copies of the logging bridge, ring registry, and trace
# sink table. There is exactly one copy of that state, in this .so.
#
# Buildable standalone (CI ABI gate + consumer smoke) without the homescreen
# tree: when this is the top-level project it establishes its own project() and
# an ENABLE_DLT option; otherwise it inherits both from the parent build.
if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.16)
    project(ihs_shared_standalone LANGUAGES CXX)
    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    if (NOT DEFINED ENABLE_DLT)
        option(ENABLE_DLT "Build the DLT logging bridge into ihs_shared" ON)
    endif ()
    if (NOT DEFINED BUILD_ACCESSIBILITY)
        option(BUILD_ACCESSIBILITY
                "Build the semantics hub into ihs_shared" OFF)
    endif ()
    if (NOT DEFINED BUILD_MCP)
        option(BUILD_MCP "Build the MCP provider registry into ihs_shared" OFF)
    endif ()
    if (NOT DEFINED ENABLE_OSGI)
        option(ENABLE_OSGI
                "Build the OSGi bundle handshake into ihs_shared" OFF)
    endif ()
endif ()

include(GNUInstallDirs)
include(GenerateExportHeader)
include(CMakePackageConfigHelpers)

set(IHS_SHARED_ABI_VERSION_STR 1.0.0)

add_library(ihs_shared SHARED
        src/ihs_api.cc
        src/trace.cc
        src/config.cc
        src/platform_view.cc
)
add_library(ivi_homescreen::ihs_shared ALIAS ihs_shared)

# Instrumented with the rest of the shell when the build asks for a sanitizer.
# Without this a ThreadSanitizer run sees the library's libc calls but none of
# its atomics, and reports the logging rings' lock-free hand-off as a data
# race.  The standalone builds of shared/ do not load the Sanitizers module.
if (COMMAND add_sanitizers)
    add_sanitizers(ihs_shared)
endif ()

set_target_properties(ihs_shared PROPERTIES
        OUTPUT_NAME ihs_shared
        VERSION ${IHS_SHARED_ABI_VERSION_STR}
        SOVERSION 1
        CXX_VISIBILITY_PRESET hidden
        C_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
)

# Generates <build>/include/ihs/ihs_export.h defining IHS_EXPORT. With the
# hidden visibility presets above, only the entry points marked IHS_EXPORT are
# candidates for export; the version script below is the belt-and-suspenders
# that also strips anything that slips through.
generate_export_header(ihs_shared
        BASE_NAME IHS
        EXPORT_FILE_NAME ${CMAKE_CURRENT_BINARY_DIR}/include/ihs/ihs_export.h
)

target_include_directories(ihs_shared
        PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

# Restrict the dynamic symbol table to the ihs_* C ABI (see ihs_shared.map).
if (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set(_ihs_version_script ${CMAKE_CURRENT_SOURCE_DIR}/ihs_shared.map)
    target_link_options(ihs_shared PRIVATE
            "LINKER:--version-script=${_ihs_version_script}")
    set_target_properties(ihs_shared PROPERTIES
            LINK_DEPENDS ${_ihs_version_script})
endif ()

# Match the shell's standard library selection (libc++ on clang builds) so the
# bridge compiled in here links cleanly against the shell.
if (TARGET toolchain)
    target_link_libraries(ihs_shared PRIVATE toolchain::toolchain)
endif ()
if (COMMAND ihs_apply_cxx_compat)
    ihs_apply_cxx_compat(ihs_shared)
endif ()

target_compile_options(ihs_shared PRIVATE -Wall -Wextra)

# Coverage instrumentation. The COVERAGE flag is handled in
# test/unit_test/CMakeLists.txt via CMAKE_CXX_FLAGS, but that runs after
# add_subdirectory(shared) in the root so ihs_shared would otherwise be built
# without --coverage and produce no .gcda data. Wire it here so lcov captures
# shared/ sources when COVERAGE=ON.
# -fprofile-update=atomic for the same reason as the test tree: ihs_shared is
# read concurrently by design (snapshot acquire from any thread), so its
# counters are raced by construction and non-atomic updates corrupt them.
if (COVERAGE)
    target_compile_options(ihs_shared PRIVATE --coverage -fprofile-update=atomic)
    target_link_options(ihs_shared PRIVATE --coverage)
endif ()

# Never unload this library: the DLT bridge owns a worker thread and per-thread
# ring TLS whose destructors must not fire against code unmapped by dlclose.
# -z nodelete pins it for the process lifetime even if a plugin that pulled it
# in is unloaded.
if (CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_link_options(ihs_shared PRIVATE "LINKER:-z,nodelete")
endif ()

# Logging capability. The generic logging surface (the ihs_log_* ABI, the ring
# registry / drain worker, and the console, file, and level-floor sinks) is
# always compiled in, so IhsApi::logging is always present. ENABLE_DLT gates
# only the DLT-specific pieces — the runtime libdlt loader and the DLT sink;
# with it off, "dlt" is simply not an available IHS_LOG_SINK and the surface
# falls back to console. The DLT sink dlopens libdlt at runtime, so even the
# ENABLE_DLT path adds no build-time dependency of its own.
find_package(Threads REQUIRED)
target_sources(ihs_shared PRIVATE
        src/logging/thread_ring.cpp
        src/logging/ring_registry.cpp
        src/logging/context_cache.cpp
        src/logging/worker.cpp
        src/logging/bridge.cpp
        src/logging/ffi_shim.cpp
        src/logging/console_sink.cpp
        src/logging/file_sink.cpp
        src/logging/sink_set.cpp
)
target_include_directories(ihs_shared PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/logging
)
target_link_libraries(ihs_shared PRIVATE Threads::Threads)

if (ENABLE_DLT)
    target_sources(ihs_shared PRIVATE
            src/logging/libdlt_loader.cpp
            src/logging/dlt_sink.cpp
    )
    target_compile_definitions(ihs_shared PRIVATE ENABLE_DLT=1)
    target_link_libraries(ihs_shared PRIVATE ${CMAKE_DL_LIBS})

endif ()

#
# Semantics hub.
#
# Only useful alongside the accessibility semantics tree that feeds it -- with
# BUILD_ACCESSIBILITY off nothing ever calls ihs_semantics_publish, so the hub
# would sit in every image as code that cannot be reached. Gated for the same
# reason as the MCP registry, though the case is milder: this is accessibility
# infrastructure rather than remote control.
#
# BUILD_MCP requires BUILD_ACCESSIBILITY in the homescreen tree, so an MCP
# build always has the hub the semantics provider reads from.
if (BUILD_ACCESSIBILITY)
    target_sources(ihs_shared PRIVATE src/semantics.cc)
    # Gates IhsApi::semantics: without the hub the sub-table's entry points do
    # not exist, so the field is null rather than pointing at absent symbols.
    target_compile_definitions(ihs_shared PUBLIC IHS_WITH_SEMANTICS=1)
    message(STATUS "Semantics hub ......... Enabled")
else ()
    message(STATUS "Semantics hub ......... Disabled")
endif ()

#
# MCP provider registry.
#
# Default OFF, and off in production images: this is the registration point for
# a surface whose whole purpose is letting something outside the process drive
# the UI. It lives in ihs_shared rather than the shell because a dlopen'd FFI
# plugin can only bind to a shared object, so a provider implemented in a
# plugin has to resolve ihs_mcp_provider_register from here -- the same reason
# the platform-view surface lives here. That is an argument about where it goes
# when it is built, not about building it always.
#
# With this off, no MCP source is compiled, no ihs_mcp_* symbol is exported,
# and the headers are not installed, so an out-of-tree consumer cannot even
# declare against a surface this build does not have.
if (BUILD_MCP)
    target_sources(ihs_shared PRIVATE src/mcp_provider.cc)
    # Tools an application declares for itself: a provider whose list comes
    # from the app rather than from the semantics tree.
    target_sources(ihs_shared PRIVATE src/mcp_app_tools.cc)
    target_compile_definitions(ihs_shared PUBLIC IHS_WITH_MCP=1)
    # The semantics provider bridges the two: it needs the hub as well as the
    # registry, so it is only built when both are.
    # The transport is framing over a socket: it routes onto ihs_mcp_registry and
    # knows nothing about tools, so it builds with the registry rather than
    # with the semantics provider.
    target_sources(ihs_shared PRIVATE src/mcp_transport.cc)
    target_include_directories(ihs_shared PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/rapidjson/include")
    if (BUILD_ACCESSIBILITY)
        target_sources(ihs_shared PRIVATE src/mcp_semantics_provider.cc)
        # rapidjson is header-only, so this adds an include path and no link
        # dependency -- the provider serializes snapshots and parses nothing
        # beyond two scalar arguments.
        target_include_directories(ihs_shared PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/rapidjson/include")
    endif ()
    message(STATUS "MCP provider registry . Enabled")
else ()
    message(STATUS "MCP provider registry . Disabled")
endif ()

#
# OSGi bundle handshake (the ihs_osgi_* C ABI).
#
# Forwarders only: this library holds no OSGi state. The registry behind them
# lives in the shell, which is an executable rather than a shared object a
# dlopen'd plugin can bind to -- the same reason the FlutterDesktop* forwarders
# are here -- so the shell installs a proc table and these call through it.
#
# It exists because the dev.osgi/bridge MethodChannel drags Flutter into the
# dependency graph of every bundle, including headless ones with no views, and
# marshals the ACTIVE report through the platform task runner at its busiest
# moment -- while the critical bundle's startup deadline is running.
#
# Gated because the surface is meaningless without that shell: with ENABLE_OSGI
# off no source here is compiled, no ihs_osgi_* symbol is exported, and
# ihs_osgi.h is not installed, so an out-of-tree consumer finds out at the
# include rather than at the link.
if (ENABLE_OSGI)
    target_sources(ihs_shared PRIVATE src/osgi_api.cc)
    message(STATUS "OSGi handshake ........ Enabled")
else ()
    message(STATUS "OSGi handshake ........ Disabled")
endif ()

# Location service (the ihs_location_* C ABI): the gpsd and geoclue providers
# and their gpsd-primary/geoclue-fallback combiner. geoclue talks D-Bus through
# sd-bus, which it loads from libsystemd.so.0 at runtime via dlopen — exactly as
# the DLT sink loads libdlt — so ihs_shared keeps no build- or link-time
# dependency on libsystemd; only libdl (for dlopen) is needed.
target_sources(ihs_shared PRIVATE
        src/location/location_api.cc
        src/location/registry.cc
        src/location/manager.cc
        src/location/gpsd_provider.cc
        src/location/geoclue_provider.cc
        src/location/fallback_source.cc
        src/location/file_source.cc
        src/location/kalman_cv.cc
        src/location/kalman_ctrv.cc
        src/location/sd_bus_dynamic.cc
)
target_link_libraries(ihs_shared PRIVATE ${CMAKE_DL_LIBS})

# Flutter desktop embedder C API forwarders (the FlutterDesktop* surface; see
# include/ihs/flutter_desktop_bridge.h). They forward to a proc table the shell
# installs at engine bring-up, so a plugin dlopen'd into the executable resolves
# the whole host ABI -- ihs_* and FlutterDesktop* alike -- from this one .so.
#
# Only meaningful inside the homescreen tree: the standalone ABI-gate build has
# no embedder to install the table, and the public embedder headers live under
# third_party/flutter, outside this directory. So the source is gated on those
# headers being present; the standalone build simply omits the forwarders (its
# ihs_* surface is unchanged). FLUTTER_DESKTOP_LIBRARY (defined in the source)
# makes the FLUTTER_EXPORT annotations resolve to default visibility despite the
# hidden preset; the version script then keeps them in the dynamic table.
set(_ihs_flutter_public
        "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/flutter/shell/platform/common/public")
if (EXISTS "${_ihs_flutter_public}/flutter_messenger.h" AND
        EXISTS "${_ihs_flutter_public}/flutter_plugin_registrar.h" AND
        EXISTS "${_ihs_flutter_public}/flutter_texture_registrar.h")
    target_sources(ihs_shared PRIVATE src/flutter_desktop_bridge.cc)
    # Only the forwarder source includes the embedder headers, but attach the
    # path at target scope: it applies consistently across generators and IDEs,
    # and no other source pulls those headers in.
    target_include_directories(ihs_shared PRIVATE "${_ihs_flutter_public}")
endif ()

#
# Install + CMake package export
#
install(TARGETS ihs_shared EXPORT ihs_shared_targets
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

# Public headers (hand-written) + the generated export header.
#
# flutter_desktop_bridge.h is deliberately not installed. Its one exported
# symbol, ihs_flutter_desktop_set_procs, is a real ihs_* entry point (the shell
# calls it to install the proc table), but the header that declares it #includes
# the Flutter embedder headers, which ihs_shared does not ship -- so an installed
# copy could not compile standalone. It is a shell-internal integration point,
# consumed in-tree from the source include directory; nothing out-of-tree needs
# to declare the setter.
# The MCP headers follow their implementation: with BUILD_MCP off there are no
# ihs_mcp_* symbols to link, so installing headers that declare them would let
# an out-of-tree consumer compile against a surface that is not there and fail
# at link instead of at the include.
#
# Others are shell-internal for the same reason -- they are the producing side
# of surfaces whose consuming side is installed, and nothing out of tree
# implements a producer. Two of them already say so in their own file comment:
#
#   ihs_semantics_host.h   installs the host that publishes the tree. Only the
#                          shell has a Flutter engine to publish from; a plugin
#                          reads through ihs_semantics.h or IhsApi::semantics.
#   ihs_mcp_registry.h     the routing layer the transport calls. A provider
#                          registers through ihs_mcp_provider.h and never
#                          addresses the registry directly.
#   ihs_mcp_transport.h    starts and stops the listener, which the shell does
#                          from its own config; an agent speaks to the socket
#                          over the wire, not to this.
#   ihs_mcp_semantics.h    "SHELL-ONLY lifecycle ... Not part of the plugin ABI"
#   platform_view_host.h   "SHELL-ONLY host seam ... NOT part of the plugin ABI"
#   ihs_osgi_host.h        "SHELL-ONLY host seam ... NOT part of the plugin ABI"
#
# Installing them publishes a producer surface as though it were supported, and
# invites an out-of-tree caller to install a second semantics host or platform
# view host, or start a second transport -- all process-global, and none a
# thing to find out by trying. The in-tree users take them from the source
# include directory, so nothing in this build depends on their being installed.
set(_ihs_header_excludes
        PATTERN "flutter_desktop_bridge.h" EXCLUDE
        PATTERN "ihs_semantics_host.h" EXCLUDE
        PATTERN "ihs_osgi_host.h" EXCLUDE
        PATTERN "ihs_mcp_registry.h" EXCLUDE
        PATTERN "ihs_mcp_transport.h" EXCLUDE
        PATTERN "ihs_mcp_semantics.h" EXCLUDE
        PATTERN "platform_view_host.h" EXCLUDE)
if (NOT BUILD_ACCESSIBILITY)
    list(APPEND _ihs_header_excludes PATTERN "ihs_semantics.h" EXCLUDE)
endif ()
if (NOT BUILD_MCP)
    list(APPEND _ihs_header_excludes
            PATTERN "ihs_mcp_provider.h" EXCLUDE
            PATTERN "ihs_mcp_app_tools.h" EXCLUDE)
endif ()
# No forwarders are compiled without ENABLE_OSGI, so installing the header would
# let a consumer declare against symbols this build does not export.
if (NOT ENABLE_OSGI)
    list(APPEND _ihs_header_excludes PATTERN "ihs_osgi.h" EXCLUDE)
endif ()
install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/include/ihs
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
        FILES_MATCHING PATTERN "*.h"
        ${_ihs_header_excludes}
)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/include/ihs/ihs_export.h
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/ihs
)

install(EXPORT ihs_shared_targets
        FILE ivi-homescreen-shared-targets.cmake
        NAMESPACE ivi_homescreen::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ivi-homescreen-shared
)

configure_package_config_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/ivi-homescreen-shared-config.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/ivi-homescreen-shared-config.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ivi-homescreen-shared
)
write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/ivi-homescreen-shared-config-version.cmake
        VERSION ${IHS_SHARED_ABI_VERSION_STR}
        COMPATIBILITY SameMajorVersion
)
install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/ivi-homescreen-shared-config.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/ivi-homescreen-shared-config-version.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ivi-homescreen-shared
)

# pkg-config for meson / Yocto / quick sanity checks.
set(PKGCONFIG_LIBDIR ${CMAKE_INSTALL_FULL_LIBDIR})
set(PKGCONFIG_INCLUDEDIR ${CMAKE_INSTALL_FULL_INCLUDEDIR})
set(IHS_SHARED_PC_VERSION ${IHS_SHARED_ABI_VERSION_STR})
configure_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/ivi-homescreen-shared.pc.in
        ${CMAKE_CURRENT_BINARY_DIR}/ivi-homescreen-shared.pc @ONLY
)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/ivi-homescreen-shared.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)
