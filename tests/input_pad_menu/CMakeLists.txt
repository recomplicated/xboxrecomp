cmake_minimum_required(VERSION 3.20)
project(input_pad_menu_regression C)
# Back + Start opens the menu, each alone goes to the title
# (src/input/pad_menu.c). Times are the test's own, so it runs on every host.
set(CMAKE_C_STANDARD 11)
enable_testing()
add_executable(input_pad_menu_test test_main.c ../../src/input/pad_menu.c)
target_include_directories(input_pad_menu_test PRIVATE ../../src/input ../../src)
if(MSVC)
    target_compile_definitions(input_pad_menu_test PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME input_pad_menu COMMAND input_pad_menu_test)
add_test(NAME input_pad_menu_off COMMAND input_pad_menu_test off)
set_tests_properties(input_pad_menu_off PROPERTIES ENVIRONMENT "RECOMP_PAD_MENU=0")
