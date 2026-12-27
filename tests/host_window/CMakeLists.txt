cmake_minimum_required(VERSION 3.20)
project(host_window_test C)
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(host_window_test test_main.c)
target_compile_definitions(host_window_test PRIVATE
    WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_include_directories(host_window_test PRIVATE
    ../../src
    ../../src/input
    ../../src/platform
    ../../src/video
)
target_link_libraries(host_window_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME host_window COMMAND host_window_test)
set_tests_properties(host_window PROPERTIES SKIP_RETURN_CODE 77)
