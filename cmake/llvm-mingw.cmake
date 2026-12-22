# Building on Windows with llvm-mingw (clang), as the fork's games are.
#
#     cmake -S <project> -B <build> -G Ninja -DCMAKE_BUILD_TYPE=Release
#           -DCMAKE_TOOLCHAIN_FILE=<toolkit>/cmake/llvm-mingw.cmake
#           -DLLVM_MINGW=<its folder>
#
# For the toolkit's tests and tools. A game sets the same options itself.
# Nothing here is read unless CMAKE_TOOLCHAIN_FILE names it.
set(LLVM_MINGW "" CACHE PATH "llvm-mingw's folder, the one with bin/")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES LLVM_MINGW)
if(NOT EXISTS "${LLVM_MINGW}/bin/x86_64-w64-mingw32-clang.exe")
    message(FATAL_ERROR "LLVM_MINGW: no llvm-mingw in '${LLVM_MINGW}'")
endif()
set(CMAKE_C_COMPILER   "${LLVM_MINGW}/bin/x86_64-w64-mingw32-clang.exe")
set(CMAKE_CXX_COMPILER "${LLVM_MINGW}/bin/x86_64-w64-mingw32-clang++.exe")
set(CMAKE_RC_COMPILER  "${LLVM_MINGW}/bin/x86_64-w64-mingw32-windres.exe")

# No fused multiply-add the guest never did, and nothing assumed that MSVC does
# not: typed aliasing, no signed overflow, relaxed volatile. Symbols in a PDB.
set(_flags "-ffp-contract=off -fno-strict-aliasing -fwrapv -fms-volatile -g -gcodeview")
set(CMAKE_C_FLAGS_INIT   "${_flags}")
set(CMAKE_CXX_FLAGS_INIT "${_flags}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static -Wl,--pdb=")

# CMake's own list, and the C++ library: a C project that takes the renderer
# has Dear ImGui's C++ in it and is linked as C.
set(CMAKE_C_STANDARD_LIBRARIES
    "-lc++ -lkernel32 -luser32 -lgdi32 -lwinspool -lshell32 -lole32 -loleaut32 -luuid -lcomdlg32 -ladvapi32"
    CACHE STRING "Libraries linked into every C program")
