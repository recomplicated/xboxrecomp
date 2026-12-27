# The pushbuffer executor and what it needs, for whoever builds it: the
# kernel library, nv2a-replay and the tests.
set(NV2A_EXEC_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/nv2a_pb_exec.c
    ${CMAKE_CURRENT_LIST_DIR}/nv2a_transform.c
    ${CMAKE_CURRENT_LIST_DIR}/nv2a_soft.c
    ${CMAKE_CURRENT_LIST_DIR}/nv2a_vsh_interp.c
    ${CMAKE_CURRENT_LIST_DIR}/nv2a_combiner.c
    ${CMAKE_CURRENT_LIST_DIR}/nv2a_perf.c)
