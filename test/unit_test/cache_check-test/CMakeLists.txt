# The engine cache tamper check (#1024).
#
# Links homescreen_ut_shell rather than compiling the check on its own: the
# guard uses cache_dir.cc, which reads Utils::IsSafeBasePath, and
# shell/utils.h pulls in the Flutter include tree.
set(TESTCASE_NAME "homescreen_cache_check_ut_test_driver")

add_executable(${TESTCASE_NAME} test_case_cache_check.cc)
add_sanitizers(${TESTCASE_NAME})
target_link_libraries(${TESTCASE_NAME} PRIVATE gtest_main homescreen_ut_shell)
if (BUILD_BACKEND_WAYLAND_EGL)
    target_link_libraries(${TESTCASE_NAME} PRIVATE PkgConfig::EGL)
endif ()

add_test(
        NAME ${TESTCASE_NAME}
        COMMAND ${TESTCASE_NAME}
)
