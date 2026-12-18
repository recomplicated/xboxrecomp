cmake_minimum_required(VERSION 3.20)
project(settings_file_regression C)
# settings.ini (src/platform/xr_settings.h, xr_ini.h): its text kept as it is
# around what changes, a variable over the file, and nv2a.ini, launcher.ini and
# mkb.ini moved into it once. Files beside the test's own executable.
set(CMAKE_C_STANDARD 11)
enable_testing()
add_executable(settings_file_test test_main.c
    ../../src/platform/xr_ini.c ../../src/platform/xr_settings.c)
target_include_directories(settings_file_test PRIVATE ../../src/platform)
if(MSVC)
    target_compile_definitions(settings_file_test PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
add_test(NAME settings_file COMMAND settings_file_test)
