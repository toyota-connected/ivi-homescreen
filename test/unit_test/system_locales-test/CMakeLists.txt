# ParseSystemLocales, the language list Flutter gets from the environment.
#
# Compiles system_locales.cc on its own: it depends on nothing in the shell.
set(TESTCASE_NAME "homescreen_system_locales_ut_test_driver")

add_executable(${TESTCASE_NAME}
        test_case_system_locales.cc
        ${PROJECT_SOURCE_DIR}/shell/system_locales.cc)
target_include_directories(${TESTCASE_NAME} PRIVATE ${PROJECT_SOURCE_DIR}/shell)
add_sanitizers(${TESTCASE_NAME})
target_link_libraries(${TESTCASE_NAME} PRIVATE gtest_main)

add_test(
        NAME ${TESTCASE_NAME}
        COMMAND ${TESTCASE_NAME}
)
