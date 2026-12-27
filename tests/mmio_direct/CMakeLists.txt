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

# A title that draws says who draws: with RECOMP_PB_EXEC and no RECOMP_NV2A_VK
# the memory layout ends the process; 0 is the CPU and goes on, if the build
# has the software back end.
include(../../src/kernel/nv2a_exec.cmake)
set(xbe ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
add_test(NAME nobody_draws COMMAND ${CMAKE_COMMAND} -E env
         --unset=RECOMP_NV2A_VK RECOMP_PB_EXEC=1 $<TARGET_FILE:mmio_direct_test> ${xbe})
set_tests_properties(nobody_draws PROPERTIES
    PASS_REGULAR_EXPRESSION "RECOMP_NV2A_VK is not: ending"
    FAIL_REGULAR_EXPRESSION "MemoryLayoutInit: complete")
add_test(NAME cpu_draws COMMAND ${CMAKE_COMMAND} -E env
         RECOMP_NV2A_VK=0 RECOMP_PB_EXEC=1 $<TARGET_FILE:mmio_direct_test> ${xbe})
if(NOT NV2A_SOFT)
    set_tests_properties(cpu_draws PROPERTIES
        PASS_REGULAR_EXPRESSION "does not draw on [^\n]*: ending"
        FAIL_REGULAR_EXPRESSION "MemoryLayoutInit: complete")
endif()
