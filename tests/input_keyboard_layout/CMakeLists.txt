cmake_minimum_required(VERSION 3.20)
project(input_keyboard_layout_regression C)
# A game's own keyboard layout (xbox_InputKeyboardLayout) and settings.ini's
# [keys] over it, in a process of its own: the bindings are made once. No SDL
# and no window, so it builds and runs on every host.
set(CMAKE_C_STANDARD 11)
enable_testing()
add_executable(input_keyboard_layout_test test_main.c
    ../../src/input/keyboard.c ../../src/input/input_map.c
    ../../src/platform/xr_ini.c ../../src/platform/xr_settings.c)
target_include_directories(input_keyboard_layout_test PRIVATE ../../src/input ../../src)
if(NOT MSVC)
    target_link_libraries(input_keyboard_layout_test PRIVATE m)
endif()
add_test(NAME input_keyboard_layout COMMAND input_keyboard_layout_test)
