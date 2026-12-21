# How wayland-vulkan chooses between the compositor and the root surface.
set(TESTCASE_NAME "homescreen_compositor_mode_ut_test_driver")

add_executable(
        ${TESTCASE_NAME}
        test_case_compositor_mode.cc
)

add_sanitizers(${TESTCASE_NAME})

target_include_directories(
        ${TESTCASE_NAME}
        PRIVATE
        ${PROJECT_SOURCE_DIR}/shell
)

target_link_libraries(
        ${TESTCASE_NAME}
        PRIVATE
        gtest_main
        toolchain::toolchain
)

add_test(
        NAME ${TESTCASE_NAME}
        COMMAND ${TESTCASE_NAME}
)
