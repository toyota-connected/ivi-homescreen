# The [security] table: the build floor and what a config file may widen.
# Links homescreen_ut_shell for the logging surface and toml++.
set(TESTCASE_NAME "homescreen_security_config_ut_test_driver")

add_executable(${TESTCASE_NAME} test_case_security_config.cc)
add_sanitizers(${TESTCASE_NAME})
target_link_libraries(${TESTCASE_NAME} PRIVATE gtest_main homescreen_ut_shell)
if (BUILD_BACKEND_WAYLAND_EGL)
    target_link_libraries(${TESTCASE_NAME} PRIVATE PkgConfig::EGL)
endif ()

add_test(
        NAME ${TESTCASE_NAME}
        COMMAND ${TESTCASE_NAME}
)
