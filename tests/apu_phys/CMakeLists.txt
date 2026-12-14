cmake_minimum_required(VERSION 3.20)
project(apu_phys_test C)
# Which copy of a physical page the APU reads: under memory model 2 the heap
# and the image have physical numbers of their own, apart from the contiguous
# window's. Cross-platform: the resolver and the heap are the same code on
# both hosts.
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(apu_phys_mem2_test test_mem2.c)
target_include_directories(apu_phys_mem2_test PRIVATE ../../src ../../src/apu ../../src/kernel)
target_link_libraries(apu_phys_mem2_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME apu_phys_mem2
         COMMAND apu_phys_mem2_test ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/conformance/test.xbe)
