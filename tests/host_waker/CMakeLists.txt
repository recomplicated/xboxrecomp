cmake_minimum_required(VERSION 3.20)
project(host_waker_test C)
# The sleep another thread can end (host_time.c) needs nothing but the
# host's clock, wait and threads, so the test builds it alone, on every host.
set(CMAKE_C_STANDARD 11)
add_executable(host_waker_test test_main.c ../../src/platform/host_time.c)
target_include_directories(host_waker_test PRIVATE ../../src/platform)
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(host_waker_test PRIVATE Threads::Threads)
endif()
enable_testing()
add_test(NAME host_waker_test COMMAND host_waker_test)
