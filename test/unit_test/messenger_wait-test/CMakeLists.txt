set(TESTCASE_NAME "messengerWaitTest")

# The bounded wait for a send posted to the platform thread.  Builds only
# messenger_wait.cc, so it needs no engine.
add_executable(${TESTCASE_NAME}
        test_case_messenger_wait.cc
        ${PROJECT_SOURCE_DIR}/shell/platform/homescreen/messenger_wait.cc
)

add_sanitizers(${TESTCASE_NAME})

target_include_directories(${TESTCASE_NAME}
        PRIVATE
        ${PROJECT_SOURCE_DIR}/shell/platform/homescreen
)

target_link_libraries(${TESTCASE_NAME}
        PRIVATE
        gtest_main
        toolchain::toolchain
)

add_test(
        NAME ${TESTCASE_NAME}
        COMMAND ${TESTCASE_NAME}
)
