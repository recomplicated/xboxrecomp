# texture_prebuild: a game's textures drawn larger ahead of playing (prebuild.h). A
# game's repository adds this folder to a build of its own program, which has main().
# Windows only (Proton runs it). VULKAN_HEADERS: a folder with vulkan/vulkan_core.h.
set(_xr "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(VULKAN_HEADERS "${_xr}/../deps/vulkan/include" CACHE PATH "Vulkan's headers")
add_library(texture_prebuild STATIC
    prebuild.c
    find.c
    make.c
    net.c
    colours.c
    set.c
    files.c
    inflate.c
    ${_xr}/src/nv2a_vk/nv2a_vk_tex.c
    ${_xr}/src/nv2a_vk/nv2a_vk_upscaled.c
    ${_xr}/src/platform/xr_settings.c
    ${_xr}/src/platform/xr_ini.c)
target_include_directories(texture_prebuild
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE ${VULKAN_HEADERS} ${_xr}/src ${_xr}/src/nv2a_vk ${_xr}/src/kernel)
target_link_libraries(texture_prebuild PUBLIC shell32)
