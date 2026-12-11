# drm-lease-manager lease source (#1002). Built standalone against a fake
# libdlmclient (dlm::Api), so it needs neither the library nor a running
# manager. The vkms cases make a real lease and skip without vkms + DRM master.
set(TESTCASE_NAME "homescreen_dlm_lease_ut_test_driver")

if (NOT TARGET PkgConfig::DRM)
    pkg_check_modules(DRM REQUIRED IMPORTED_TARGET libdrm)
endif ()

add_executable(
        ${TESTCASE_NAME}
        ${PROJECT_SOURCE_DIR}/shell/backend/drm_lease_manager/dlm_lease.cc
        test_case_dlm_lease.cc
)

add_sanitizers(${TESTCASE_NAME})

target_include_directories(
        ${TESTCASE_NAME}
        PRIVATE
        ${PROJECT_SOURCE_DIR}/shell
        ${PROJECT_SOURCE_DIR}/shared/include
        ${CMAKE_BINARY_DIR}/shared/include
        ${CMAKE_BINARY_DIR}/shell
)

target_link_libraries(
        ${TESTCASE_NAME}
        PRIVATE
        gtest_main
        PkgConfig::DRM
        ivi_homescreen::ihs_shared
        Threads::Threads
        toolchain::toolchain
)

add_test(
        NAME ${TESTCASE_NAME}
        COMMAND ${TESTCASE_NAME}
)

# The vkms cards are shared by every test that drives them; one at a time
# under ctest -j (#1010).
set_tests_properties(${TESTCASE_NAME} PROPERTIES RESOURCE_LOCK vkms)
