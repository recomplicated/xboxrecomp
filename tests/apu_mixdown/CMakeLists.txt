cmake_minimum_required(VERSION 3.20)
project(apu_mixdown_test C)
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(apu_mixdown_test test_main.c)
target_include_directories(apu_mixdown_test PRIVATE ../../src ../../src/apu)
# The whole runtime: the APU delivers its interrupt and resolves physical
# addresses through the kernel.
target_link_libraries(apu_mixdown_test PRIVATE xboxrecomp)
enable_testing()
# With no effects chain loaded, every bin is mixed down. tests/apu_gp checks
# the other side: with a chain loaded, a send bin alone is not heard.
add_test(NAME apu_mixdown_all COMMAND apu_mixdown_test)
