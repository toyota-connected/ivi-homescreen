# test-case specific settings
# when creating new test-case, you need to change here
set(TESTCASE_NAME "homescreen_configuration_ut_test_driver")
set(TESTCASE_CC test_case_configuration.cc;
                test_case_configuration_getCliOverrides.cc;
                test_case_configuration_PrintConfig.cc;
                test_case_configuration_msaa.cc;
                test_case_configuration_pixel_ratio.cc;
                test_case_configuration_runtime_mode.cc;)

add_executable(${TESTCASE_NAME} ${TESTCASE_CC})
add_sanitizers(${TESTCASE_NAME})
target_compile_definitions(${TESTCASE_NAME} PRIVATE
    SOURCE_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    UNIT_TEST_APP_BUNDLE="${UNIT_TEST_APP_BUNDLE}"
)
target_link_libraries(${TESTCASE_NAME} PRIVATE gtest_main homescreen_ut_shell)

add_test(
        NAME ${TESTCASE_NAME}
        COMMAND ${TESTCASE_NAME}
)

install(DIRECTORY files DESTINATION ${CMAKE_CURRENT_BINARY_DIR})