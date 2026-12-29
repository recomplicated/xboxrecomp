# The host's window on the title's picture.
add_library(xbox_video STATIC
    host_window.c
    fb_overlay.c
)
target_include_directories(xbox_video PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)
# xbox_input: the windows record keys in its key table (keyboard.c).
# xbox_nv2a: the window scans out the PVIDEO overlay (nv2a_mmio_hook.c).
target_link_libraries(xbox_video PUBLIC xbox_input xbox_nv2a xr_settings)
if(ANDROID)
    # The activity's window, its events and android_main (host_window_android.c).
    target_sources(xbox_video PRIVATE host_window_android.c
        ${CMAKE_ANDROID_NDK}/sources/android/native_app_glue/android_native_app_glue.c)
    target_include_directories(xbox_video PRIVATE
        ${CMAKE_ANDROID_NDK}/sources/android/native_app_glue)
    target_link_libraries(xbox_video PUBLIC android log)
elseif(NOT WIN32)
    # The framebuffer window on POSIX hosts: SDL2, on the process main thread
    # (host_window_sdl.c), which then also pumps the events the game
    # controllers are read from.
    find_package(SDL2 REQUIRED)
    target_sources(xbox_video PRIVATE host_window_sdl.c)
    target_link_libraries(xbox_video PUBLIC SDL2::SDL2)
endif()
