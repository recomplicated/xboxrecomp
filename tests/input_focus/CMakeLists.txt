cmake_minimum_required(VERSION 3.20)
project(input_focus_regression C)
# Pads are the title's only with the focus (src/input/xinput_device.c,
# input_focus.c): what it, the menu and the motors get as the focus goes and
# comes. XInput is the test's own. SDL withholds the pads itself.
if(NOT WIN32)
    message(FATAL_ERROR "XInput is Windows-only")
endif()
set(CMAKE_C_STANDARD 11)
enable_testing()
add_executable(input_focus_test test_main.c
    ../../src/input/xinput_device.c ../../src/input/pad_gate.c
    ../../src/input/pad_hold.c ../../src/input/rumble_map.c
    ../../src/platform/xr_ini.c ../../src/platform/xr_settings.c)
target_include_directories(input_focus_test PRIVATE ../../src/input ../../src)
add_executable(input_focus_window_test test_window.c ../../src/input/input_focus.c)
target_include_directories(input_focus_window_test PRIVATE ../../src/input ../../src)
target_link_libraries(input_focus_window_test PRIVATE user32)
if(MSVC)
    target_compile_definitions(input_focus_test PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME input_focus COMMAND input_focus_test)
add_test(NAME input_focus_window COMMAND input_focus_window_test)
set_tests_properties(input_focus PROPERTIES ENVIRONMENT "RECOMP_PAD_MENU_MS=60;RECOMP_RUMBLE=on;RECOMP_SETTINGS=0")
