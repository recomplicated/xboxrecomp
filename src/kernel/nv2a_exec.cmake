# The pushbuffer executor and what it and the menu need, for whoever builds it: the
# kernel library, nv2a-replay and the tests.
set(NV2A_EXEC_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/nv2a_pb_exec.c
    ${CMAKE_CURRENT_LIST_DIR}/nv2a_transform.c
    ${CMAKE_CURRENT_LIST_DIR}/nv2a_vsh_interp.c
    ${CMAKE_CURRENT_LIST_DIR}/nv2a_combiner.c
    ${CMAKE_CURRENT_LIST_DIR}/nv2a_perf.c
    ${CMAKE_CURRENT_LIST_DIR}/nv2a_late.c
    ${CMAKE_CURRENT_LIST_DIR}/missing_calls.c)
if(NOT TARGET host_log)             # else the platform library has it
    list(APPEND NV2A_EXEC_SOURCES ${CMAKE_CURRENT_LIST_DIR}/../platform/host_log.c)
endif()

# The software back end is in the build while its file is there. Delete the
# file and the rest builds and runs, on Vulkan only. NV2A_SOFT is empty then:
# the tests of what it draws are left out.
file(GLOB NV2A_SOFT CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/nv2a_soft.c)
if(NV2A_SOFT)
    list(APPEND NV2A_EXEC_SOURCES ${NV2A_SOFT})
    add_compile_definitions(XBOXRECOMP_NV2A_SOFT)
endif()
