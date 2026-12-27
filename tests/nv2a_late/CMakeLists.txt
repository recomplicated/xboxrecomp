cmake_minimum_required(VERSION 3.20)
project(nv2a_late_test C)
# The time is the test's, and so are the looks and the writing: no threads.
set(CMAKE_C_STANDARD 11)
add_executable(nv2a-late-test nv2a_late_test.c ../../src/kernel/nv2a_late.c
    ../../src/kernel/nv2a_perf.c ../../src/platform/host_log.c)
target_include_directories(nv2a-late-test PRIVATE ../../src/kernel ../../src)
target_compile_definitions(nv2a-late-test PRIVATE NV2A_PERF_NO_SAMPLER NV2A_LATE_NO_WRITER)
if(MSVC)
    target_compile_options(nv2a-late-test PRIVATE /W4)
    target_compile_definitions(nv2a-late-test PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
enable_testing()
add_test(NAME nv2a-late COMMAND nv2a-late-test)
add_test(NAME nv2a-late-files COMMAND nv2a-late-test files)
set_tests_properties(nv2a-late-files PROPERTIES
    ENVIRONMENT RECOMP_LATE_LOG=${CMAKE_CURRENT_BINARY_DIR}/late)
