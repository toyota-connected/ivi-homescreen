# A GL texture registered, looked up and unregistered by its id and by its GL
# name (plugins #350).  The test exports the engine's symbols itself, as
# messenger_send-test does, so no libflutter_engine.so is needed; the
# plugin-owned path it exercises makes no GL call.
set(TESTCASE_NAME "homescreen_gl_texture_alias_ut_test_driver")

add_executable(${TESTCASE_NAME} test_case_gl_texture_alias.cc unused_exports.c)
set_target_properties(${TESTCASE_NAME} PROPERTIES ENABLE_EXPORTS ON)
add_sanitizers(${TESTCASE_NAME})
target_link_libraries(${TESTCASE_NAME} PRIVATE gtest_main homescreen_ut_shell)
if (BUILD_BACKEND_WAYLAND_EGL)
    target_link_libraries(${TESTCASE_NAME} PRIVATE PkgConfig::EGL)
endif ()

add_test(
        NAME ${TESTCASE_NAME}
        COMMAND ${TESTCASE_NAME}
)
