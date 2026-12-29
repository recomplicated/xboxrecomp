cmake_minimum_required(VERSION 3.20)
project(nv2a_capture_test C)
enable_testing()
include(../../src/kernel/nv2a_exec.cmake)
# Draws a capture again on the CPU, every pixel as in <raw>; in a build that
# cannot, follows its commands.
function(add_replay name capture raw)
    if(NV2A_SOFT)
        add_test(NAME ${name} COMMAND nv2a-replay ${capture} --mode draw --expect ${raw} ${ARGN})
    else()
        add_test(NAME ${name} COMMAND nv2a-replay ${capture} --mode walk ${ARGN})
    endif()
endfunction()
set(CMAKE_C_STANDARD 11)
find_package(Threads REQUIRED)
set(K ${CMAKE_CURRENT_SOURCE_DIR}/../../src/kernel)
add_executable(nv2a-capture-test nv2a_capture_test.c ${K}/nv2a_capture.c
    ${NV2A_EXEC_SOURCES})
target_include_directories(nv2a-capture-test PRIVATE ${K} ${K}/..)
if(MSVC)
    target_compile_definitions(nv2a-capture-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-capture-test PRIVATE m Threads::Threads)
endif()
add_subdirectory(../../tools/nv2a_replay nv2a_replay)
# The same, captured from <prefix>.boot: from the first command on.
add_executable(nv2a-capture-boot-test nv2a_capture_test.c ${K}/nv2a_capture.c
    ${NV2A_EXEC_SOURCES})
target_include_directories(nv2a-capture-boot-test PRIVATE ${K} ${K}/..)
target_compile_definitions(nv2a-capture-boot-test PRIVATE CAPTURE_BOOT)
if(MSVC)
    target_compile_definitions(nv2a-capture-boot-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-capture-boot-test PRIVATE m Threads::Threads)
endif()
set(B ${CMAKE_CURRENT_BINARY_DIR}/boot)
add_test(NAME nv2a-capture-boot COMMAND nv2a-capture-boot-test ${B})
set_tests_properties(nv2a-capture-boot PROPERTIES FIXTURES_SETUP captured-boot)
add_replay(nv2a-replay-boot ${B}-1.nvcap ${B}.raw)
set_tests_properties(nv2a-replay-boot PROPERTIES FIXTURES_REQUIRED captured-boot)

# One frame in two, asked for by a call: one file with a gap.
add_executable(nv2a-capture-every-test nv2a_capture_test.c ${K}/nv2a_capture.c
    ${NV2A_EXEC_SOURCES})
target_include_directories(nv2a-capture-every-test PRIVATE ${K} ${K}/..)
target_compile_definitions(nv2a-capture-every-test PRIVATE CAPTURE_EVERY)
if(MSVC)
    target_compile_definitions(nv2a-capture-every-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-capture-every-test PRIVATE m Threads::Threads)
endif()
set(E ${CMAKE_CURRENT_BINARY_DIR}/every)
add_test(NAME nv2a-capture-every COMMAND nv2a-capture-every-test ${E})
set_tests_properties(nv2a-capture-every PROPERTIES FIXTURES_SETUP captured-every)
add_replay(nv2a-replay-every ${E}-0.nvcap ${E}.raw)
set_tests_properties(nv2a-replay-every PROPERTIES FIXTURES_REQUIRED captured-every)

# Offsets on more pages than a table of offsets held, resolved long before the
# capture: every page in it, and the frame the same.
add_executable(nv2a-capture-pages-test nv2a_capture_test.c ${K}/nv2a_capture.c
    ${NV2A_EXEC_SOURCES})
target_include_directories(nv2a-capture-pages-test PRIVATE ${K} ${K}/..)
target_compile_definitions(nv2a-capture-pages-test PRIVATE CAPTURE_PAGES)
if(MSVC)
    target_compile_definitions(nv2a-capture-pages-test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-capture-pages-test PRIVATE m Threads::Threads)
endif()
set(G ${CMAKE_CURRENT_BINARY_DIR}/pages)
add_test(NAME nv2a-capture-pages COMMAND nv2a-capture-pages-test ${G})
set_tests_properties(nv2a-capture-pages PROPERTIES FIXTURES_SETUP captured-pages TIMEOUT 30)
add_replay(nv2a-replay-pages ${G}-0.nvcap ${G}.raw)
set_tests_properties(nv2a-replay-pages PROPERTIES FIXTURES_REQUIRED captured-pages)

set(P ${CMAKE_CURRENT_BINARY_DIR}/frame)
add_test(NAME nv2a-capture COMMAND nv2a-capture-test ${P})
set_tests_properties(nv2a-capture PROPERTIES FIXTURES_SETUP captured)
# Drawn again from the file alone, every pixel the same; and again in the same
# process, where the first pass's leftovers must not show.
add_replay(nv2a-replay ${P}-0.nvcap ${P}.raw)
add_replay(nv2a-replay-twice ${P}-0.nvcap ${P}.raw --repeat 2)
add_test(NAME nv2a-replay-walk COMMAND nv2a-replay ${P}-0.nvcap --mode walk)
add_test(NAME nv2a-replay-transform COMMAND nv2a-replay ${P}-0.nvcap --mode transform)
set_tests_properties(nv2a-replay nv2a-replay-twice nv2a-replay-walk nv2a-replay-transform
    PROPERTIES FIXTURES_REQUIRED captured)
if(XBOXRECOMP_NV2A_VK)
    # On Vulkan: that it runs and shows the frame. Its pixels are not the CPU's
    # (filtering, sub-texel positions); tests/nv2a_vk checks those.
    add_test(NAME nv2a-replay-vulkan COMMAND nv2a-replay ${P}-0.nvcap --mode vulkan --repeat 2)
    set_tests_properties(nv2a-replay-vulkan PROPERTIES FIXTURES_REQUIRED captured
        SKIP_RETURN_CODE 77)
endif()
