# FlutterDesktopMessengerSendWithReply on a real TaskRunner, against a fake
# engine.  The test exports the engine's symbols itself, which
# LibFlutterEngine::Load takes for a preloaded engine, so no libflutter_engine.so
# is needed.
set(TESTCASE_NAME "messengerSendTest")

add_executable(${TESTCASE_NAME} test_case_messenger_send.cc unused_exports.c)
set_target_properties(${TESTCASE_NAME} PROPERTIES ENABLE_EXPORTS ON)
add_sanitizers(${TESTCASE_NAME})
target_link_libraries(${TESTCASE_NAME} PRIVATE gtest homescreen_ut_shell)
if (BUILD_BACKEND_WAYLAND_EGL)
    target_link_libraries(${TESTCASE_NAME} PRIVATE PkgConfig::EGL)
endif ()

add_test(
        NAME ${TESTCASE_NAME}
        COMMAND ${TESTCASE_NAME}
)
