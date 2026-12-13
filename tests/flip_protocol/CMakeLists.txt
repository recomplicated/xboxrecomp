cmake_minimum_required(VERSION 3.20)
project(flip_protocol_test C)
# Every ordering of a few swaps against the flip hold's rule
# (docs/technical/flip-completion.md). Pure: no threads, no clock, every
# host.
set(CMAKE_C_STANDARD 11)
add_executable(flip_protocol_test test_main.c ../../src/kernel/nv2a_flip_hold.c)
target_include_directories(flip_protocol_test PRIVATE ../../src/kernel)
enable_testing()
add_test(NAME flip_protocol_test COMMAND flip_protocol_test)
