# TYPICAL_TEST_SOURCES      : all *.cc files of typical test
# TYPICAL_TEST_DEFINITIONS  : compile definition of typical test
# TYPICAL_TEST_INC_DIRS     : include directories of typical test
# TYPICAL_TEST_LINK_LIBS    : link libraries of typical test
get_target_property(TYPICAL_TEST_SOURCES ${PROJECT_NAME} SOURCES)
list(FILTER TYPICAL_TEST_SOURCES EXCLUDE REGEX ".*main\.cc")
# Relative to shell/; a source outside the tree (V4L2WC_DIR) is already
# absolute.
list(TRANSFORM TYPICAL_TEST_SOURCES PREPEND ${PROJECT_SOURCE_DIR}/shell/
        REGEX "^[^/]")
list(APPEND TYPICAL_TEST_SOURCES ${PROJECT_SOURCE_DIR}/test/unit_test/unit_test_utils/unit_test_utils.cc)

# If TYPICAL_TEST_DEFINITIONS is set to the same as the homescreen build, it will change depending on the cmake arguments.
# When tweaking TYPICAL_TEST_DEFINITIONS in CMakeLists.txt for each test case, it is better to always set TYPICAL_TEST_DEFINITIONS the same.
# Therefore, TYPICAL_TEST_DEFINITIONS is set one by one without including options.cmake and plugins.cmake.
list(APPEND TYPICAL_TEST_DEFINITIONS ENABLE_XDG_CLIENT)
list(APPEND TYPICAL_TEST_DEFINITIONS ENABLE_EGL)
list(APPEND TYPICAL_TEST_DEFINITIONS BUILD_EXAMPLES)
list(APPEND TYPICAL_TEST_DEFINITIONS HAVE_STRCHRNUL)
list(APPEND TYPICAL_TEST_DEFINITIONS EGL_NO_X11)
list(APPEND TYPICAL_TEST_DEFINITIONS MESA_EGL_NO_X11_HEADERS)
list(APPEND TYPICAL_TEST_DEFINITIONS HAVE_MEMFD_CREATE)
list(APPEND TYPICAL_TEST_DEFINITIONS PATH_PREFIX="${CMAKE_INSTALL_PREFIX}")
list(APPEND TYPICAL_TEST_DEFINITIONS EXE_OUTPUT_NAME="${EXE_OUTPUT_NAME}")
list(APPEND TYPICAL_TEST_DEFINITIONS WL_EGL_PLATFORM)
list(APPEND TYPICAL_TEST_DEFINITIONS FILAMENT_SUPPORTS_WAYLAND)
list(APPEND TYPICAL_TEST_DEFINITIONS ASIO_STANDALONE)
list(APPEND TYPICAL_TEST_DEFINITIONS ASIO_HEADER_ONLY)
list(APPEND TYPICAL_TEST_DEFINITIONS ASIO_NO_TYPEID)
list(APPEND TYPICAL_TEST_DEFINITIONS ASIO_DISABLE_HANDLER_TYPE_REQUIREMENTS)
list(APPEND TYPICAL_TEST_DEFINITIONS ASIO_NO_DEPRECATED)

list(APPEND TYPICAL_TEST_DEFINITIONS UNIT_TEST)

if (BUILD_COMPOSITOR)
    list(APPEND TYPICAL_TEST_DEFINITIONS BUILD_COMPOSITOR=1)
else ()
    list(APPEND TYPICAL_TEST_DEFINITIONS BUILD_COMPOSITOR=0)
endif ()

list(APPEND TYPICAL_TEST_DEFINITIONS TEST_APP_BUNDLE_PATH="${UNIT_TEST_APP_BUNDLE}")
list(APPEND TYPICAL_TEST_DEFINITIONS GOLDEN_IMAGE_PATH="${CMAKE_BINARY_DIR}/test/unit_test/test_images_golden/")
list(APPEND TYPICAL_TEST_DEFINITIONS TEST_IMAGE_PATH="${CMAKE_BINARY_DIR}/test/unit_test/test_images/")

include (TestBigEndian)
TEST_BIG_ENDIAN(IS_BIG_ENDIAN)
list(APPEND TYPICAL_TEST_DEFINITIONS IS_ARCH_BIG_ENDIAN=${IS_BIG_ENDIAN})

# Match the shell target: when the Wayland-Vulkan backend is built (and so may
# coexist with DRM-KMS-Vulkan), configure <vulkan/vulkan.h> with the Wayland WSI
# so the shell sources reused here as TYPICAL_TEST_SOURCES (register_backends.cc
# / flutter_view.cc reach both Vulkan backend headers) see
# VkWaylandSurfaceCreateInfoKHR. Mirrors shell/CMakeLists.txt.
if (BUILD_BACKEND_WAYLAND_VULKAN)
    list(APPEND TYPICAL_TEST_DEFINITIONS VK_USE_PLATFORM_WAYLAND_KHR=1)
endif ()

get_target_property(TYPICAL_TEST_INC_DIRS ${PROJECT_NAME} INCLUDE_DIRECTORIES)
list(APPEND TYPICAL_TEST_INC_DIRS ${CMAKE_BINARY_DIR}/shell)
list(APPEND TYPICAL_TEST_INC_DIRS ${PROJECT_SOURCE_DIR}/test/unit_test/unit_test_utils)
get_target_property(TYPICAL_TEST_LINK_LIBS ${PROJECT_NAME} LINK_LIBRARIES)
set(CMAKE_THREAD_PREFER_PTHREAD ON)
include(FindThreads)

# Calculate test coverage
#
# -fprofile-update=atomic is required, not an optimization: gcov's counters are
# plain increments by default, so two threads executing the same instrumented
# line race and can leave a counter negative. geninfo then refuses the whole
# capture ("Unexpected negative count"), failing the coverage job rather than
# just skewing a number. Any test that runs instrumented code on more than one
# thread hits this. The atomic updates cost throughput, which the coverage
# build can afford and the other builds never see.
if(COVERAGE)
    set(CMAKE_CXX_FLAGS  "${CMAKE_CXX_FLAGS} --coverage -fprofile-update=atomic")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} --coverage")
    file(COPY ${CMAKE_CURRENT_SOURCE_DIR}/run-ut-coverage.sh
        DESTINATION ${CMAKE_BINARY_DIR})
endif()

# Shared OBJECT library: compile all shell + unit_test_utils sources ONCE
# and let every test driver link against it. Avoids the O(N_tests × M_sources)
# recompilation that the old pattern caused — 22 tests × ~25 shell TUs was
# ~550 redundant compilation units (very visible in CI with -DCOVERAGE=ON).
#
# OBJECT (not STATIC) is intentional: CMake expands an OBJECT library into
# a flat list of .o files in each consumer's link command, identical to how
# ${TYPICAL_TEST_SOURCES} behaved when compiled directly into each executable.
# This eliminates the circular-dependency link-ordering issue that a STATIC
# archive has between libflutter.a and libplatform_homescreen.a: with a flat
# .o list the GNU linker resolves back-references on its normal forward pass.
#
# Coverage: all test drivers write gcda hits into the shared .o files' gcda
# paths (sequential accumulation). Do NOT use ctest -j > 1 with COVERAGE=ON.
add_library(homescreen_ut_shell OBJECT
    ${TYPICAL_TEST_SOURCES}
    ${PROJECT_SOURCE_DIR}/shell/input/wake_event_fd.cc
)
target_compile_definitions(homescreen_ut_shell
    # PUBLIC: test executables inherit the compile-time defines (UNIT_TEST,
    # TEST_APP_BUNDLE_PATH, GOLDEN_IMAGE_PATH, ASIO_* flags, etc.) so they
    # do not need to repeat them in each per-test CMakeLists.
    PUBLIC
    ${TYPICAL_TEST_DEFINITIONS}
)
target_include_directories(homescreen_ut_shell
    # PUBLIC so that every test driver that links against the archive
    # automatically inherits the shell and unit_test_utils include paths,
    # without each per-test CMakeLists needing to repeat them.
    PUBLIC
    ${TYPICAL_TEST_INC_DIRS}
    # unit_test_utils.cc (in the archive) and test case .cc files both
    # include gtest/gtest.h; propagate it through the archive.
    $<TARGET_PROPERTY:gtest,INTERFACE_INCLUDE_DIRECTORIES>
    # platform_homescreen is linked PRIVATE below (to keep its INTERFACE_SOURCES
    # from being compiled into every driver), which also drops its PUBLIC
    # include-dir usage requirements. Some shell headers reused as
    # TYPICAL_TEST_SOURCES (flutter_view.h / engine.h) and test cases
    # (test_case_text_input.cc) include platform_homescreen's public headers
    # (flutter_desktop_view_controller_state.h, flutter_desktop_engine_state.h),
    # so re-propagate just its include dirs here.
    $<TARGET_PROPERTY:platform_homescreen,INTERFACE_INCLUDE_DIRECTORIES>
)
# platform_homescreen is a STATIC library that re-exports its platform-view
# sources (platform_views_handler.cc / platform_view_registry.cc /
# platform_view_touch.cc) as INTERFACE_SOURCES via target_sources(... PUBLIC ...)
# — so every target that links it *compiles* those .cc into itself. That is fine
# for the shell binary (a static archive only pulls .o on demand), but this
# OBJECT library's object files are always linked, and linking platform_homescreen
# PUBLIC would re-propagate its INTERFACE_SOURCES to every test driver as well.
# The driver would then compile the same three TUs a second time, producing
# "multiple definition of PlatformViewsHandler/PlatformViewRegistry/PlatformViewTouch"
# at link time. So split platform_homescreen out of the PUBLIC link set and link
# it PRIVATE: its interface sources are then compiled exactly once — here, into
# homescreen_ut_shell — while its archive (and usage requirements) still
# propagate to the drivers that link this object library. Keep everything else
# PUBLIC so drivers inherit the transitive link deps (wayland, EGL, flutter,
# toolchain isystem paths).
#
# Use a LOCAL copy for the split: the old-style test subdirectories added below
# link ${TYPICAL_TEST_LINK_LIBS} directly and rely on platform_homescreen's
# PUBLIC include dirs (flutter_desktop_*.h), so the shared variable must stay
# intact.
set(HOMESCREEN_UT_SHELL_PUBLIC_LIBS ${TYPICAL_TEST_LINK_LIBS})
list(REMOVE_ITEM HOMESCREEN_UT_SHELL_PUBLIC_LIBS platform_homescreen)
target_link_libraries(homescreen_ut_shell
    PUBLIC
    ${HOMESCREEN_UT_SHELL_PUBLIC_LIBS}
    toolchain::toolchain
    PRIVATE
    platform_homescreen
)

# TYPICAL_TEST_INC_DIRS carries the shell target's include directories, which
# cover the generated protocol headers' output dir -- but an include directory
# is not a build-order dependency, so nothing here makes the codegen run first.
# In a fresh build directory the headers do not exist yet and every driver that
# links this object library fails on wayland_client.hpp. Depend on the codegen
# directly.
if (COMMAND ivi_wayland_protocol_deps)
    ivi_wayland_protocol_deps(homescreen_ut_shell)
endif ()


#add_subdirectory(template-test-case)
add_subdirectory(utils-test)
add_subdirectory(cache_dir-test)
if (BUILD_SECURITY_HARDENING)
    add_subdirectory(cache_check-test)
    add_subdirectory(preload_check-test)
    add_subdirectory(security_config-test)
    add_subdirectory(tracer_check-test)
endif ()
add_subdirectory(system_locales-test)
# VkImage external textures (flutter/flutter#188855); no GPU needed.
add_subdirectory(vk_external_texture-test)
# Texture make/clear span accounting and the shutdown drain; no GPU needed.
add_subdirectory(texture_span-test)
# A GL texture reached by its id and by its GL name (plugins #350).
add_subdirectory(gl_texture_alias-test)
# The send path, against a fake engine exported by the test.
add_subdirectory(messenger_send-test)
# wl_touch frame batching; no compositor needed (see that dir's CMakeLists).
add_subdirectory(touch_frame-test)
# One text input per Wayland seat; fake backend, no compositor needed.
add_subdirectory(text_input_seats-test)
# Per-seat device ids and keyboard merge; no compositor needed.
add_subdirectory(seat_input-test)
# Watchdog shutdown latency (the systemctl stop hang).
add_subdirectory(watchdog_shutdown-test)
# A teardown that never ends must not keep the process alive.
add_subdirectory(shutdown_guard-test)
# xdg_toplevel.close ends the shell; mock compositor, no GPU.
if (BUILD_BACKEND_WAYLAND_EGL OR BUILD_BACKEND_WAYLAND_VULKAN)
    add_subdirectory(toplevel_close-test)
endif ()
# flutter_view-test and app-test require a live Wayland compositor connection
# (Display::Display calls wl_display_connect / App::BuildDisplays).  They have
# been moved to test/integration/ and are not run by the unit-test-coverage job.
add_subdirectory(configuration-test-case)
if (ENABLE_OSGI)
    add_subdirectory(osgi_config-test)
    add_subdirectory(osgi_startup-test)
    add_subdirectory(osgi_orchestrator-test)
    add_subdirectory(osgi_bridge-test)
    # The channel handler itself, driven through a stub messenger and the
    # standard codec. Separate from osgi_bridge-test because that one owns its
    # registry with a fake DartPortApi, while this one reaches the singleton.
    add_subdirectory(osgi_bridge_plugin-test)
    add_subdirectory(osgi_vsync-test)
    # Links libihs_shared rather than the shell: the ihs_osgi_* forwarders are
    # only compiled into it when ENABLE_OSGI is on.
    add_subdirectory(ihs_osgi-test)
    # Links both: the C surface driven against a real registry through the host
    # table, which is the only place the two halves of the FFI path meet.
    add_subdirectory(osgi_host-test)
endif ()
add_subdirectory(output_resolver-test)
add_subdirectory(ihs_pv-test)
add_subdirectory(layer_geometry-test)
add_subdirectory(display_rotation-test)
add_subdirectory(layer_scanout-test)
add_subdirectory(presentation-test)
# GlCompositor exists wherever an EGL backend is built.
if (BUILD_COMPOSITOR AND (BUILD_BACKEND_WAYLAND_EGL OR BUILD_BACKEND_DRM_KMS_EGL))
    add_subdirectory(layer_draw_gl-test)
endif ()
# LayerCompositor exists wherever a Vulkan backend is built.
if (BUILD_COMPOSITOR AND (BUILD_BACKEND_WAYLAND_VULKAN OR BUILD_BACKEND_DRM_KMS_VULKAN))
    add_subdirectory(layer_draw_vk-test)
endif ()
# VulkanBackingStore belongs to the wayland-vulkan backend, and is only built
# with the compositor.
if (BUILD_BACKEND_WAYLAND_VULKAN AND BUILD_COMPOSITOR)
    add_subdirectory(vk_store_dmabuf-test)
endif ()
if (BUILD_BACKEND_WAYLAND_VULKAN)
    add_subdirectory(dmabuf_feedback_start-test)
    add_subdirectory(surface_size_latch-test)
    add_subdirectory(frame_wait-test)
    add_subdirectory(swapchain_extent-test)
    add_subdirectory(compositor_mode-test)
endif ()
# The shared-queue interposer behind both Vulkan backends.
if (BUILD_BACKEND_WAYLAND_VULKAN OR BUILD_BACKEND_DRM_KMS_VULKAN)
    add_subdirectory(queue_interposer-test)
    # Impeller and Vulkan backing stores: the engine probe and the gate on reuse.
    add_subdirectory(impeller_stores-test)
endif ()
# The Vulkan dma-buf importer's short-allocation arithmetic (#723). Header-only
# logic, but gated with the importer it belongs to -- same reasoning as
# egl_import_modifiers-test below.
if (BUILD_COMPOSITOR AND (BUILD_BACKEND_WAYLAND_VULKAN OR BUILD_BACKEND_DRM_KMS_VULKAN))
    add_subdirectory(vk_import_slack-test)
endif ()
add_subdirectory(deferred_retire_set-test)
# The SOFTWARE_SHM grant's buffers and release relay live in the platform-view
# host, which only a compositor build has.
if (BUILD_COMPOSITOR)
    add_subdirectory(shm_slots-test)
endif ()
# The EGL dma-buf importer only exists when an EGL backend is built. The test
# also includes drm_fourcc.h for the format constants, so it needs libdrm in its
# own right -- same gate the two drm_* tests below use.
if (BUILD_COMPOSITOR AND (BUILD_BACKEND_WAYLAND_EGL OR BUILD_BACKEND_DRM_KMS_EGL)
        AND TARGET PkgConfig::DRM)
    add_subdirectory(egl_import_modifiers-test)
endif ()
# The EGL release fence the platform-view paths hand an explicit-sync producer.
# No libdrm here: the case asserts on the exported fd, not on format constants.
if (BUILD_COMPOSITOR AND (BUILD_BACKEND_WAYLAND_EGL OR BUILD_BACKEND_DRM_KMS_EGL))
    add_subdirectory(egl_release_fence-test)
endif ()
# The PAGE_FLIP_EVENT drain race behind #367. Drives libdrm and an eventfd
# directly -- no shell sources -- so it builds wherever libdrm was found, not
# only under a DRM-KMS backend. Skips itself without vkms + DRM master.
if (TARGET PkgConfig::DRM)
    add_subdirectory(drm_flip_wake-test)
endif ()
# drm_render_node::Of, the platform-view host's render_device fallback,
# against libdrm on the machine's own cards. Header-only; skips without a card.
if (TARGET PkgConfig::DRM)
    add_subdirectory(drm_render_node-test)
endif ()
# Which EGL vendors destroy the application's GBM device at exit. Header-only;
# the string match needs no display.
if (TARGET PkgConfig::EGL)
    add_subdirectory(egl_native_gbm-test)
endif ()
# The same race through the real DrmDisplay: DrainReadyFlips and WakeFlipDrain
# with the card's reader thread running. Needs the display sources and drm-cxx,
# which exist once a DRM-KMS backend is configured; the mechanism test above
# needs neither. Skips itself without vkms + DRM master.
if (TARGET drm-cxx)
    add_subdirectory(drm_flip_waker-test)
    add_subdirectory(drm_plane_formats-test)
endif ()
# T1 — drives the real LeaseClient against a mock drm-lease-v1 compositor.
# Needs no GPU/compositor, so it runs anywhere the lease client is built.
if (BUILD_BACKEND_WAYLAND_LEASED_DRM)
    add_subdirectory(lease_client-test)
    # T2 — kernel-real lease on vkms. Skips itself without vkms + DRM master, so
    # it is safe to build and run everywhere; it only does real work under sudo.
    #
    # Needs both halves of the leased scanout path it drives: the software sink
    # (BUILD_SOFTWARE_SINK_DRM) and the output provider, whose drm-cxx only
    # exists once a DRM-KMS backend pulls in cmake/drm_kms.cmake. Configure e.g.
    #   -DBUILD_BACKEND_WAYLAND_LEASED_DRM=ON -DBUILD_BACKEND_SOFTWARE=ON \
    #   -DBUILD_BACKEND_DRM_KMS_EGL=ON -DBUILD_UNIT_TESTS=ON
    if (BUILD_SOFTWARE_SINK_DRM AND TARGET drm-cxx)
        add_subdirectory(leased_drm_vkms-test)
    endif ()
endif ()
if (BUILD_BACKEND_DRM_LEASE_MANAGER)
    add_subdirectory(dlm_lease-test)
endif ()
if (BUILD_BACKEND_DRM_KMS_EGL OR BUILD_BACKEND_DRM_KMS_VULKAN)
    # What a display can scan out, by where the buffer is in memory (#946,
    # #954, #955); no display needed.
    add_subdirectory(drm_contiguous_scanout-test)
    # Input routing on the seat both backends share.
    add_subdirectory(drm_seat-test)
endif ()
# The GL-composited platform-view release path, driven through a real
# DrmCompositor on a vkms card. Needs the DRM-EGL backend (for DrmBackend) and
# the compositor (for DrmCompositor); skips itself when no vkms card is loaded,
# so it is safe to build and run unprivileged and in CI.
if (BUILD_BACKEND_DRM_KMS_EGL AND BUILD_COMPOSITOR)
    add_subdirectory(drm_backend_vkms-test)
endif ()
# The other half of --drm-rotation on drm-kms-egl (#848): no compositor, so
# the picture is turned at present. Needs the capture module to read it back.
if (BUILD_BACKEND_DRM_KMS_EGL AND NOT BUILD_COMPOSITOR AND IVI_DRM_HAVE_CAPTURE)
    add_subdirectory(drm_backend_vkms_turn-test)
endif ()
# The software-renderer opt-in lives in the Vulkan backend's device_caps, so the
# test has nothing to link against without it.
if (BUILD_BACKEND_DRM_KMS_VULKAN)
    add_subdirectory(vk_software_gate-test)
    add_subdirectory(scanout_layout-test)
    # A real VulkanDrmBackend on a vkms card. Skips itself when no vkms card is
    # loaded or no Vulkan device can import dma-buf, so it is safe in CI.
    add_subdirectory(drm_backend_vkms_vk-test)
endif ()
add_subdirectory(timer-test)
add_subdirectory(watchdog-test)
add_subdirectory(wake_event_fd-test)
add_subdirectory(memory_pressure-test)
add_subdirectory(libinput_log-test)
add_subdirectory(log_default_context-test)
add_subdirectory(frame_clock-test)
add_subdirectory(partial_repaint_gate-test)
# EglProcessResolver is compiled only with a GL-based backend, so its test has
# nothing to link against otherwise. The source list these drivers are built
# from is the shell target's own, which means it already follows the backend
# gating -- and a test subdirectory that does not follow it too is a build
# break in any configuration nobody happens to run.
if (BUILD_BACKEND_WAYLAND_EGL OR BUILD_BACKEND_HEADLESS_EGL OR
        BUILD_BACKEND_DRM_KMS_EGL)
    add_subdirectory(gl_process_resolver-test)
    # GlCompositor::CanBlit is inline, but the test hands it a real GL entry
    # point, which only a GL-based backend links.
    add_subdirectory(gl_compositor_can_blit-test)
endif ()
# headless-egl is compiled only when its backend is.
if (BUILD_BACKEND_HEADLESS_EGL)
    add_subdirectory(headless_egl_no_encode-test)
endif ()
add_subdirectory(shared_library-test)
add_subdirectory(platform_info-test)
add_subdirectory(backing_store_pool-test)
# The wayland vsync grid exists only in a Wayland build -- same reasoning as
# gl_process_resolver-test above.
if (BUILD_BACKEND_WAYLAND_EGL OR BUILD_BACKEND_WAYLAND_VULKAN)
    add_subdirectory(wayland_vsync_grid-test)
    add_subdirectory(wayland_io-test)
    add_subdirectory(wayland_display_memory-test)
endif ()
if (BUILD_BACKEND_DRM_KMS_VULKAN)
    add_subdirectory(drm_mode_divergence-test)
    # What --drm-rotation needs from a display (#838); pure, no display needed.
    add_subdirectory(drm_rotation_caps-test)
endif ()
add_subdirectory(compositor_registry-test)
add_subdirectory(platform_view_registry-test)
add_subdirectory(platform_view_scene-test)
add_subdirectory(backend_output_binding-test)
add_subdirectory(display_metadata-test)
add_subdirectory(flip_arm-test)
add_subdirectory(flip_sinks-test)
add_subdirectory(vsync_park-test)
add_subdirectory(vsync_pace-test)
add_subdirectory(frame_queue_governor-test)
add_subdirectory(late_frame_catch_up-test)
add_subdirectory(slow_impeller_driver-test)
add_subdirectory(damage_since-test)
add_subdirectory(flip_grace-test)
add_subdirectory(repaint_window-test)
add_subdirectory(mutation_stack-test)
# The MCP registry is only compiled into ihs_shared when BUILD_MCP is on, so
# its tests would have nothing to link against otherwise.
if (BUILD_MCP)
    add_subdirectory(mcp_provider-test)
    add_subdirectory(mcp_app_tools-test)
    # The transport routes onto the registry and needs nothing else.
    add_subdirectory(mcp_transport-test)
    # The semantics provider needs the hub as well as the registry.
    if (BUILD_ACCESSIBILITY)
        add_subdirectory(mcp_semantics_provider-test)
    endif ()
endif ()
add_subdirectory(pixel_swizzle-test)
add_subdirectory(scale_policy-test)
add_subdirectory(semantics_action_args-test)
add_subdirectory(text_input-test)
# texture-test is gone: 812ea05f removed textures/texture.h, the header its only
# case included, and there is no textures/ anywhere in the tree. The test went
# with it rather than being repaired against code that no longer exists.

# The accessibility sources are only part of the shell target (and therefore of
# TYPICAL_TEST_SOURCES) when BUILD_ACCESSIBILITY is configured on.
if (BUILD_ACCESSIBILITY)
    add_subdirectory(semantics_translator-test)
    add_subdirectory(accessibility_tree-test)
    add_subdirectory(semantics_publisher-test)
    # The hub itself is only in ihs_shared when BUILD_ACCESSIBILITY is on.
    add_subdirectory(semantics_hub-test)
    # Needs the AccessKit bindings, so it follows the source it covers.
    if (BUILD_ACCESSKIT)
        add_subdirectory(accesskit_consumer-test)
    endif ()
endif ()
