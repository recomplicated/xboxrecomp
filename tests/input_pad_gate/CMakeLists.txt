cmake_minimum_required(VERSION 3.20)
project(input_pad_gate_regression C)
# What is held on a pad when the host's menu opens or closes stays with the
# one it was pressed for (src/input/pad_gate.c). Runs on every host.
set(CMAKE_C_STANDARD 11)
enable_testing()
add_executable(input_pad_gate_test test_main.c ../../src/input/pad_gate.c)
target_include_directories(input_pad_gate_test PRIVATE ../../src/input ../../src)
add_test(NAME input_pad_gate COMMAND input_pad_gate_test)
