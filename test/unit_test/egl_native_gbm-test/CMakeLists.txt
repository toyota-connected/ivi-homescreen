# Which EGL vendors destroy the application's GBM device at exit
# (ihs::egl::VendorDestroysGbmDeviceAtExit): the string match only, so no
# display is needed.
set(TESTCASE_NAME "homescreen_egl_native_gbm_ut_test_driver")

add_executable(${TESTCASE_NAME}
        test_case_egl_native_gbm.cc
)

add_sanitizers(${TESTCASE_NAME})

target_include_directories(${TESTCASE_NAME}
        PRIVATE
        ${PROJECT_SOURCE_DIR}/shell
)

target_link_libraries(${TESTCASE_NAME}
        PRIVATE
        gtest_main
        PkgConfig::EGL
)

add_test(
        NAME ${TESTCASE_NAME}
        COMMAND ${TESTCASE_NAME}
)
