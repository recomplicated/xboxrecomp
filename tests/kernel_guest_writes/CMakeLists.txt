cmake_minimum_required(VERSION 3.20)
project(kernel_guest_writes_test C)
# Windows only: off it the pages' faults come to the title's own handler.
if(NOT WIN32)
    return()
endif()
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(kernel_guest_writes_test test_main.c)
target_include_directories(kernel_guest_writes_test PRIVATE ../../src/kernel)
target_link_libraries(kernel_guest_writes_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME kernel_guest_writes_test COMMAND kernel_guest_writes_test
         ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
