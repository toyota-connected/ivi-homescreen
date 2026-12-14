# The ptrace tracer check (#1022).  Links homescreen_ut_shell for the logging
# surface and toml++; the check itself has no other dependency.
set(TESTCASE_NAME "homescreen_tracer_check_ut_test_driver")

add_executable(${TESTCASE_NAME} test_case_tracer_check.cc)
add_sanitizers(${TESTCASE_NAME})
target_link_libraries(${TESTCASE_NAME} PRIVATE gtest_main homescreen_ut_shell)
if (BUILD_BACKEND_WAYLAND_EGL)
    target_link_libraries(${TESTCASE_NAME} PRIVATE PkgConfig::EGL)
endif ()

add_test(
        NAME ${TESTCASE_NAME}
        COMMAND ${TESTCASE_NAME}
)
