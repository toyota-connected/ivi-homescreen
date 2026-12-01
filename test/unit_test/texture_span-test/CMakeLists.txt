set(TESTCASE_NAME "textureSpanTest")

# Make/clear-current span accounting and the shutdown drain.  Builds only
# texture_span.cc, so it needs neither GL nor an engine.
add_executable(${TESTCASE_NAME}
        test_case_texture_span.cc
        ${PROJECT_SOURCE_DIR}/shell/platform/homescreen/texture_span.cc
)

add_sanitizers(${TESTCASE_NAME})

target_include_directories(${TESTCASE_NAME}
        PRIVATE
        ${PROJECT_SOURCE_DIR}/shell/platform/homescreen
        ${PROJECT_SOURCE_DIR}/third_party/flutter
        ${PROJECT_SOURCE_DIR}/third_party/flutter/shell/platform/common/public
)

target_link_libraries(${TESTCASE_NAME}
        PRIVATE
        gtest_main
        toolchain::toolchain
        vulkan_headers
)

add_test(
        NAME ${TESTCASE_NAME}
        COMMAND ${TESTCASE_NAME}
)
