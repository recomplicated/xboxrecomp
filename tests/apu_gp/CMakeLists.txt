cmake_minimum_required(VERSION 3.20)
project(apu_gp_test C)
# The GP effects runtime with an effects program of our
# own: loaded through the doorbell from GP scratch, run each frame, outputs
# compared with tools/apu's interpreter (test_expect.h; both generated files
# are made by tools/apu/gp_fx_testprog.py).
set(CMAKE_C_STANDARD 11)
add_subdirectory(../.. runtime)
add_executable(apu_gp_test test_main.c test_chain.c)
target_include_directories(apu_gp_test PRIVATE ../../src ../../src/apu)
target_link_libraries(apu_gp_test PRIVATE xboxrecomp)
enable_testing()
add_test(NAME apu_gp COMMAND apu_gp_test)
set_tests_properties(apu_gp PROPERTIES
                     ENVIRONMENT "RECOMP_APU_DSP_ACK=auto")
