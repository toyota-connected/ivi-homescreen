# The loader injection check (#1023).  preload_probe is the library the tests
# inject: LD_PRELOADed into a death-test child, and dlopen()ed from a directory
# the check does not trust.
set(TESTCASE_NAME "homescreen_preload_check_ut_test_driver")

add_library(preload_probe SHARED preload_probe.c)

add_executable(${TESTCASE_NAME} test_case_preload_check.cc)
add_sanitizers(${TESTCASE_NAME})
target_link_libraries(${TESTCASE_NAME} PRIVATE gtest_main homescreen_ut_shell
        ${CMAKE_DL_LIBS})
if (BUILD_BACKEND_WAYLAND_EGL)
    target_link_libraries(${TESTCASE_NAME} PRIVATE PkgConfig::EGL)
endif ()
target_compile_definitions(${TESTCASE_NAME} PRIVATE
        PRELOAD_PROBE_PATH="$<TARGET_FILE:preload_probe>")
add_dependencies(${TESTCASE_NAME} preload_probe)

add_test(
        NAME ${TESTCASE_NAME}
        COMMAND ${TESTCASE_NAME}
)
