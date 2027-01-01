cmake_minimum_required(VERSION 3.20)
project(nv2a_vk_test C)
enable_testing()
include(../../src/kernel/nv2a_exec.cmake)
set(CMAKE_C_STANDARD 11)
set(K ${CMAKE_CURRENT_SOURCE_DIR}/../../src/kernel)
set(V ${CMAKE_CURRENT_SOURCE_DIR}/../../src/nv2a_vk)

# Texture decode: no Vulkan needed.
add_executable(nv2a-vk-tex-test nv2a_vk_tex_test.c ${V}/nv2a_vk_tex.c)
target_include_directories(nv2a-vk-tex-test PRIVATE ${K} ${V})
add_test(NAME nv2a-vk-tex COMMAND nv2a-vk-tex-test)

# The fragment shaders cut down to a state: no Vulkan needed.
add_executable(nv2a-vk-shrink-test nv2a_vk_shrink_test.c ${V}/nv2a_vk_shrink.c)
target_include_directories(nv2a-vk-shrink-test PRIVATE ${V})
if(NOT WIN32)
    target_link_libraries(nv2a-vk-shrink-test PRIVATE m)
endif()
add_test(NAME nv2a-vk-shrink COMMAND nv2a-vk-shrink-test)

# A scene's projection from its draws' matrices: no Vulkan needed.
add_executable(nv2a-vk-projection-test nv2a_vk_projection_test.c ${V}/nv2a_vk_projection.c)
target_include_directories(nv2a-vk-projection-test PRIVATE ${K} ${V})
if(NOT WIN32)
    target_link_libraries(nv2a-vk-projection-test PRIVATE m)
endif()
add_test(NAME nv2a-vk-projection COMMAND nv2a-vk-projection-test)

# The larger textures' colours: no Vulkan needed.
set(U ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/texture_upscale)
add_executable(texture-colours-test texture_colours_test.c ${U}/colours.c)
target_include_directories(texture-colours-test PRIVATE ${U})
if(NOT WIN32)
    target_link_libraries(texture-colours-test PRIVATE m)
endif()
add_test(NAME texture-colours COMMAND texture-colours-test)

# What the games' texture programs share: no Vulkan needed.
add_executable(texture-files-test texture_files_test.c ${U}/files.c ${U}/inflate.c
    ${V}/nv2a_vk_tex.c)
target_include_directories(texture-files-test PRIVATE ${U} ${K} ${V})
add_test(NAME texture-files COMMAND texture-files-test)

# Draws through the executor, read back (-DXBOXRECOMP_NV2A_VK=ON): 77, skipped,
# where there is no Vulkan 1.3 device. The window output's test has the
# performance panel with -DXBOXRECOMP_IMGUI=<Dear ImGui's folder>.
include(${V}/nv2a_vk.cmake)
if(XBOXRECOMP_NV2A_VK)
    # Which card has which quirks: no Vulkan device needed.
    add_executable(nv2a-vk-quirks-test nv2a_vk_quirks_test.c ${V}/nv2a_vk_quirks.c)
    target_include_directories(nv2a-vk-quirks-test PRIVATE ${V} ${XBOXRECOMP_VULKAN_INCLUDE})
    add_test(NAME nv2a-vk-quirks COMMAND nv2a-vk-quirks-test)

    add_executable(nv2a-vk-draw-test nv2a_vk_draw_test.c ${NV2A_EXEC_SOURCES}
        ${K}/guest_guard.c ${K}/guest_writes.c ${K}/nv2a_capture.c ${K}/../platform/recomp_exit_hook.c
        ${CMAKE_CURRENT_SOURCE_DIR}/../../tools/texture_upscale/set.c)      # makes files to read
    nv2a_vk_add_to(nv2a-vk-draw-test)
    target_include_directories(nv2a-vk-draw-test PRIVATE ${K} ${K}/..)
    target_compile_definitions(nv2a-vk-draw-test PRIVATE NV2A_PERF_NO_SAMPLER)
    if(NOT WIN32)
        target_sources(nv2a-vk-draw-test PRIVATE ${K}/../platform/win32_compat.c)
        target_compile_definitions(nv2a-vk-draw-test PRIVATE _GNU_SOURCE)
        target_link_libraries(nv2a-vk-draw-test PRIVATE m dl)
        if(NOT ANDROID)                 # its libc has the threads
            target_link_libraries(nv2a-vk-draw-test PRIVATE pthread)
        endif()
    endif()
    # Each test on its own, from a fresh start, so they run side by side and
    # none depends on what another left: once as it is, once with every
    # pipeline of a state's own made before its draw.
    file(STRINGS nv2a_vk_draw_test.c runs REGEX "RUN\\(test_[a-z0-9_]+\\)")
    string(REGEX MATCHALL "test_[a-z0-9_]+" runs "${runs}")
    list(REMOVE_DUPLICATES runs)
    # The limit only catches a hang. Measured worst on an RTX 3080, four at
    # once: 42 s with the driver's shader cache empty (shader-compile.
    # test_combiners), 36 s for an unexplained stall; 9 s as a rule.
    set(limit 120)
    # Each test keeps its compiled pipelines in a file of its own. The
    # driver's cache does not do: NVIDIA's keeps several files per exe, and a
    # copy started beside 8 others got one without its pipelines (test_combiners
    # 35 s, not 0.6 s).
    set(cache ${CMAKE_CURRENT_BINARY_DIR}/pipelines)
    file(MAKE_DIRECTORY ${cache})
    foreach(t IN LISTS runs)
        add_test(NAME nv2a-vk-draw.${t} COMMAND nv2a-vk-draw-test ${t})
        add_test(NAME nv2a-vk-shader-compile.${t} COMMAND nv2a-vk-draw-test ${t})
        set_tests_properties(nv2a-vk-draw.${t} nv2a-vk-shader-compile.${t} PROPERTIES
            SKIP_RETURN_CODE 77 TIMEOUT ${limit})
        set_tests_properties(nv2a-vk-draw.${t} PROPERTIES
            ENVIRONMENT RECOMP_NV2A_VK_PIPELINE_CACHE=${cache}/draw.${t}.cache)
        set_tests_properties(nv2a-vk-shader-compile.${t} PROPERTIES ENVIRONMENT
            "RECOMP_NV2A_VK_SHADER_COMPILE=sync;RECOMP_NV2A_VK_PIPELINE_CACHE=${cache}/shader-compile.${t}.cache")
    endforeach()
    # Shaders cut down to the state: each one is. And whole, to compare.
    foreach(t test_alpha test_dither test_fade test_texture test_border test_combiners
              test_color_sum test_two_sided test_stages test_depth_textures test_depth_kinds
              test_w_buffer test_fog test_polygon_offset test_near_surfaces test_depth_corners test_lines_and_points test_many
              test_formats test_scale test_title_blur test_fixed_states test_vertex_paths)
        add_test(NAME nv2a-vk-shrunk.${t} COMMAND nv2a-vk-draw-test ${t})
        set_tests_properties(nv2a-vk-shrunk.${t} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT ${limit}
            FAIL_REGULAR_EXPRESSION "could not be made smaller" ENVIRONMENT
            "RECOMP_NV2A_VK_SHRINK=1;RECOMP_NV2A_VK_SHADER_COMPILE=sync;RECOMP_NV2A_VK_PIPELINE_CACHE=${cache}/shrunk.${t}.cache")
        add_test(NAME nv2a-vk-whole.${t} COMMAND nv2a-vk-draw-test ${t})
        set_tests_properties(nv2a-vk-whole.${t} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT ${limit} ENVIRONMENT
            "RECOMP_NV2A_VK_SHRINK=0;RECOMP_NV2A_VK_SHADER_COMPILE=sync;RECOMP_NV2A_VK_PIPELINE_CACHE=${cache}/whole.${t}.cache")
    endforeach()
    # Vertex programs as shaders of their own, as on Arm's GPUs.
    foreach(t test_programs test_program_corners test_vertex_formats test_vertex_sources
              test_vertex_paths test_fog test_w_buffer)
        add_test(NAME nv2a-vk-own-programs.${t} COMMAND nv2a-vk-draw-test ${t})
        set_tests_properties(nv2a-vk-own-programs.${t} PROPERTIES
            SKIP_RETURN_CODE 77 TIMEOUT ${limit} ENVIRONMENT
            "RECOMP_NV2A_VK_OWN_PROGRAMS=1;RECOMP_NV2A_VK_SHADER_COMPILE=sync;RECOMP_NV2A_VK_PIPELINE_CACHE=${cache}/own-programs.${t}.cache")
    endforeach()
    # Fewer passes, as on a GPU that draws in tiles: whatever clears, samples or copies what
    # was drawn.
    set(tiles ${runs})
    list(FILTER tiles INCLUDE REGEX
        "test_(whole_clears|clear|depth|float_depth|stencil|sizes|drawn.*|blit.*|late.*|touch.*|many|part_clear|w_buffer|title_over_depth|equal_depths|reports?|report_quiet|scale|title_blur|present|refused|polygon_offset|depth_corners)$")
    foreach(t IN LISTS tiles)
        add_test(NAME nv2a-vk-tiles.${t} COMMAND nv2a-vk-draw-test ${t})
        set_tests_properties(nv2a-vk-tiles.${t} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT ${limit}
            ENVIRONMENT
            "RECOMP_NV2A_VK_TILES=1;RECOMP_NV2A_VK_PIPELINE_CACHE=${cache}/tiles.${t}.cache")
    endforeach()
    # The title's writes noted by page instead of found by comparing, as on Android.
    foreach(t test_blits test_blit_on_card test_blit_through_memory test_title_over_depth
              test_cpu_writes test_drawn test_late test_touch test_texture test_formats test_sizes
              test_many test_clear test_part_clear test_depth_textures test_upscaled_drawn
              test_upscaled_linear test_scale test_title_blur test_refused)
        add_test(NAME nv2a-vk-written.${t} COMMAND nv2a-vk-draw-test ${t})
        set_tests_properties(nv2a-vk-written.${t} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT ${limit}
            FAIL_REGULAR_EXPRESSION "cannot be noted" ENVIRONMENT
            "RECOMP_NV2A_VK_WRITTEN=1;RECOMP_NV2A_VK_PIPELINE_CACHE=${cache}/written.${t}.cache")
    endforeach()
    # The Vulkan commands made by a thread of their own; and that one behind, with little room.
    foreach(t IN LISTS runs)
        add_test(NAME nv2a-vk-recorded.${t} COMMAND nv2a-vk-draw-test ${t})
        set_tests_properties(nv2a-vk-recorded.${t} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT ${limit}
            ENVIRONMENT
            "RECOMP_NV2A_VK_RECORD_THREAD=always;RECOMP_NV2A_VK_PIPELINE_CACHE=${cache}/recorded.${t}.cache")
        add_test(NAME nv2a-vk-recorded-late.${t} COMMAND nv2a-vk-draw-test ${t})
        set_tests_properties(nv2a-vk-recorded-late.${t} PROPERTIES SKIP_RETURN_CODE 77
            TIMEOUT ${limit} ENVIRONMENT
            "RECOMP_NV2A_VK_RECORD_THREAD=always;TEST_RECORD_RING=8192;TEST_RECORD_SEED=7;RECOMP_NV2A_VK_PIPELINE_CACHE=${cache}/recorded-late.${t}.cache")
    endforeach()
    # The code for every card's quirks at once, on this one. The tests ask TILES what to expect.
    foreach(t test_alpha test_stencil test_depth test_clear test_many test_part_clear test_two_sided
              test_programs test_fixed_states test_depth_textures test_polygon_offset
              test_scale test_title_blur test_reports test_depth_writers)
        add_test(NAME nv2a-vk-quirks.${t} COMMAND nv2a-vk-draw-test ${t})
        set_tests_properties(nv2a-vk-quirks.${t} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT ${limit}
            ENVIRONMENT
            "RECOMP_NV2A_VK_QUIRKS=cull-at-bind,stencil-masks,depth-writers,part-clear,masked-alpha,general-shaders,tiles,cut-passes;RECOMP_NV2A_VK_TILES=1;RECOMP_NV2A_VK_PIPELINE_CACHE=${cache}/quirks.${t}.cache")
    endforeach()
    foreach(order pixels arrival)
        add_test(NAME nv2a-vk-prepare.${order} COMMAND nv2a-vk-draw-test prepare)
        set_tests_properties(nv2a-vk-prepare.${order} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT ${limit}
            PASS_REGULAR_EXPRESSION "general pipelines ready before the start.*2 samples from here on.*compiled ahead: ok"
            ENVIRONMENT "RECOMP_NV2A_VK=1;RECOMP_NV2A_VK_COMPILE_ORDER=${order};RECOMP_NV2A_VK_COMPILE_THREADS=1;RECOMP_NV2A_VK_PIPELINE_CACHE=${cache}/prepare.${order}.cache")
    endforeach()
    add_test(NAME nv2a-vk-quit COMMAND nv2a-vk-draw-test quit)
    set_tests_properties(nv2a-vk-quit PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT ${limit}
        ENVIRONMENT "RECOMP_NV2A_VK=1;RECOMP_NV2A_VK_PIPELINE_CACHE=${cache}/quit.cache")
    # What is compiled ahead for a quality has every shader it draws with.
    foreach(aa msaa4 ssaa2)
        foreach(alpha pixel soft sharp sample)
            set(t ${aa}-${alpha})
            add_test(NAME nv2a-vk-listed.${t} COMMAND nv2a-vk-draw-test listed)
            set_tests_properties(nv2a-vk-listed.${t} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT ${limit}
                ENVIRONMENT "RECOMP_NV2A_VK=1;RECOMP_NV2A_VK_SHADER_COMPILE=off;RECOMP_NV2A_VK_AA=${aa};RECOMP_NV2A_VK_ALPHA_TEST_AA=${alpha};RECOMP_NV2A_VK_PIPELINE_CACHE=${cache}/listed.${t}.cache")
        endforeach()
    endforeach()
    # RECOMP_NV2A_VK=1 where no driver is found: one line, and the process ends.
    add_test(NAME nv2a-vk-asked-but-absent COMMAND nv2a-vk-draw-test no-vulkan)
    set_tests_properties(nv2a-vk-asked-but-absent PROPERTIES TIMEOUT ${limit}
        PASS_REGULAR_EXPRESSION "asks for Vulkan, which cannot start [^\n]*: ending"
        FAIL_REGULAR_EXPRESSION "still running"
        ENVIRONMENT "RECOMP_NV2A_VK=1;VK_DRIVER_FILES=none.json;VK_ICD_FILENAMES=none.json")
    if(WIN32)                           # opens a window, off the screen
        add_test(NAME nv2a-vk-present COMMAND nv2a-vk-draw-test present)
        set_tests_properties(nv2a-vk-present PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT ${limit})
        add_test(NAME nv2a-vk-present.draw COMMAND nv2a-vk-draw-test present)   # Android's way
        set_tests_properties(nv2a-vk-present.draw PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT ${limit}
            ENVIRONMENT "RECOMP_PRESENT_DRAW=1")
        # With the thread, and one queue for it and the window.
        foreach(n 1 2)
            add_test(NAME nv2a-vk-present.recorded-${n} COMMAND nv2a-vk-draw-test present)
            set_tests_properties(nv2a-vk-present.recorded-${n} PROPERTIES SKIP_RETURN_CODE 77
                TIMEOUT ${limit})
        endforeach()
        set_tests_properties(nv2a-vk-present.recorded-1 PROPERTIES ENVIRONMENT
            "RECOMP_NV2A_VK_RECORD_THREAD=always;TEST_ONE_QUEUE=1;TEST_RECORD_SEED=7")
        set_tests_properties(nv2a-vk-present.recorded-2 PROPERTIES ENVIRONMENT
            "RECOMP_NV2A_VK_RECORD_THREAD=always")
    endif()
endif()
if(MSVC)
    target_compile_definitions(nv2a-vk-tex-test PRIVATE _CRT_SECURE_NO_WARNINGS)
    if(TARGET nv2a-vk-draw-test)
        target_compile_definitions(nv2a-vk-draw-test PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
endif()
