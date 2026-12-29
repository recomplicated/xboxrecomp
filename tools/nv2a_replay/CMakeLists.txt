cmake_minimum_required(VERSION 3.20)
project(nv2a_replay C)

# Draws a captured frame again offline (main.c; the parts: replay.h). Its own project: a
# title's build does not need it.
set(CMAKE_C_STANDARD 11)
find_package(Threads REQUIRED)
set(NV2A_REPLAY_KERNEL ${CMAKE_CURRENT_SOURCE_DIR}/../../src/kernel)
include(${NV2A_REPLAY_KERNEL}/nv2a_exec.cmake)
add_executable(nv2a-replay main.c runtime.c capture.c play.c picture.c watch.c list.c
    ${NV2A_REPLAY_KERNEL}/nv2a_pb_walk.c ${NV2A_EXEC_SOURCES})
target_include_directories(nv2a-replay PRIVATE
    ${NV2A_REPLAY_KERNEL} ${NV2A_REPLAY_KERNEL}/..)
if(MSVC)
    target_compile_options(nv2a-replay PRIVATE /O2 /GS-)
    target_compile_definitions(nv2a-replay PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(nv2a-replay PRIVATE m Threads::Threads)
endif()
# -DXBOXRECOMP_NV2A_VK=ON adds --mode vulkan.
include(${CMAKE_CURRENT_SOURCE_DIR}/../../src/nv2a_vk/nv2a_vk.cmake)
if(XBOXRECOMP_NV2A_VK)
    target_sources(nv2a-replay PRIVATE textures.c ${NV2A_REPLAY_KERNEL}/guest_guard.c
        ${NV2A_REPLAY_KERNEL}/guest_writes.c
        ${NV2A_REPLAY_KERNEL}/nv2a_capture.c       # the renderer's capture key and menu
        ${NV2A_REPLAY_KERNEL}/../platform/recomp_exit_hook.c)
    if(NOT WIN32)
        target_sources(nv2a-replay PRIVATE ${NV2A_REPLAY_KERNEL}/../platform/win32_compat.c)
        target_compile_definitions(nv2a-replay PRIVATE _GNU_SOURCE)
        target_link_libraries(nv2a-replay PRIVATE dl)
    endif()
    nv2a_vk_add_to(nv2a-replay)
endif()
