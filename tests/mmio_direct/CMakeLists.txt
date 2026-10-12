cmake_minimum_required(VERSION 3.20)
project(mmio_direct_test C)
# The direct APU register path (xbox_MmioRead/xbox_MmioWrite) against a live
# memory layout, on every host.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(mmio_direct_test test_main.c)
target_include_directories(mmio_direct_test PRIVATE
    ../../src ../../src/kernel ../../src/apu ../../src/nv2a ../../src/platform)
target_link_libraries(mmio_direct_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME mmio_direct
         COMMAND mmio_direct_test
                 ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
