# Cross-compiles the Windows build (x86-64, .exe) from Linux with Clang and
# the MinGW-w64 headers and libraries:
#   sudo apt install clang-18 mingw-w64 g++-mingw-w64-x86-64-posix
#   ./build.sh --windows          (or: cmake -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake ...)
# A native Windows build uses clang-cl instead: see build.ps1.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(ACME_MINGW_TRIPLE x86_64-w64-mingw32)
set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_C_COMPILER_TARGET ${ACME_MINGW_TRIPLE})
set(CMAKE_CXX_COMPILER_TARGET ${ACME_MINGW_TRIPLE})
set(CMAKE_RC_COMPILER ${ACME_MINGW_TRIPLE}-windres)

# Use the POSIX-threads flavour of MinGW's libstdc++ (std::thread, std::mutex).
# LLVM's linker: the usual one for Clang + MinGW. -pthread links winpthread,
# which the POSIX-threads libstdc++ needs.
set(CMAKE_C_FLAGS_INIT "")
set(CMAKE_CXX_FLAGS_INIT "")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld -pthread")
execute_process(COMMAND ${ACME_MINGW_TRIPLE}-g++-posix -print-libgcc-file-name
    OUTPUT_VARIABLE _libgcc OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(_libgcc)
    get_filename_component(_gccdir "${_libgcc}" DIRECTORY)
    get_filename_component(_gccver "${_gccdir}" NAME)
    set(_inc "/usr/lib/gcc/${ACME_MINGW_TRIPLE}/${_gccver}/include/c++")
    string(APPEND CMAKE_CXX_FLAGS_INIT
        " -nostdinc++ -isystem ${_inc} -isystem ${_inc}/${ACME_MINGW_TRIPLE} -isystem ${_inc}/backward")
    string(APPEND CMAKE_EXE_LINKER_FLAGS_INIT " -L${_gccdir}")
    set(CMAKE_SHARED_LINKER_FLAGS_INIT "${CMAKE_EXE_LINKER_FLAGS_INIT}")
endif()

# <Windows.h> etc. as spelled by sources written on Windows.
string(APPEND CMAKE_C_FLAGS_INIT " -isystem ${CMAKE_CURRENT_LIST_DIR}/mingw-shims")
string(APPEND CMAKE_CXX_FLAGS_INIT " -isystem ${CMAKE_CURRENT_LIST_DIR}/mingw-shims")

set(CMAKE_FIND_ROOT_PATH /usr/${ACME_MINGW_TRIPLE})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# Run Windows test executables through Wine when it is installed.
find_program(ACME_WINE wine)
if(ACME_WINE)
    set(CMAKE_CROSSCOMPILING_EMULATOR ${ACME_WINE})
endif()
