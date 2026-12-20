# The size of a window's swapchain images.  Header-only unit under test; needs the
# Vulkan headers, not a device.
set(TESTCASE_NAME "homescreen_swapchain_extent_ut_test_driver")

add_executable(
        ${TESTCASE_NAME}
        test_case_swapchain_extent.cc
)

add_sanitizers(${TESTCASE_NAME})

target_include_directories(
        ${TESTCASE_NAME}
        PRIVATE
        ${PROJECT_SOURCE_DIR}/shell
        ${PROJECT_SOURCE_DIR}/third_party/Vulkan-Headers/include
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
