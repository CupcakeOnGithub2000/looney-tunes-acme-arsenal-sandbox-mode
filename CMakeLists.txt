# =============================================================================
#  Looney Tunes: Acme Arsenal (575207D2) - PC static recompilation
#  Toolchain: XenonRecomp + XenonAnalyse, Clang 18+ and Ninja, on
#    Linux   (clang/clang++)             ./build.sh
#    Windows (clang-cl, Visual Studio)   .\build.ps1
#    Windows (MinGW-w64 clang/gcc)       cross-compile: ./build.sh --windows
#
#  Two-stage configure (build.sh does both stages for you):
#    Stage 1: no ./ppc output yet. Only the tools are configured
#             (XenonAnalyse, XenonRecomp, find_helpers).
#    Stage 2: ./ppc/ppc_config.h exists. The recompiled game code and the
#             runtime are configured too, and ppc_recomp.*.cpp is re-globbed.
# =============================================================================
cmake_minimum_required(VERSION 3.20)

project(AcmeArsenalRecomp LANGUAGES C CXX)

# MinGW g++ may build the tools, installer and tests; the generated code needs Clang.
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT MINGW)
    message(FATAL_ERROR
        "XenonRecomp output needs Clang (weak aliases, __builtin_assume, x86 intrinsics).\n"
        "Configure with: -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++")
endif()
if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 18 AND NOT (MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU"))
    message(FATAL_ERROR "Clang ${CMAKE_CXX_COMPILER_VERSION} found; XenonRecomp requires Clang 18 or later.")
endif()

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(ACME_TITLE_ID      "575207D2")
set(ACME_BIN_DIR       "${CMAKE_SOURCE_DIR}/bin" CACHE PATH "Where the game and installer executables go")
set(XENONRECOMP_DIR    "${CMAKE_SOURCE_DIR}/tools/XenonRecomp" CACHE PATH "XenonRecomp checkout")
set(ACME_PPC_DIR       "${CMAKE_SOURCE_DIR}/ppc"               CACHE PATH "XenonRecomp output directory")
set(ACME_PPC_OPT_LEVEL "-O2" CACHE STRING
    "Optimisation for the generated PPC code in every configuration. -O0 makes\
 stack frames so large that deep guest recursion overflows the host stack.")
option(ACME_NATIVE_ARCH "Compile the generated code with -march=native (else -march=sandybridge)" OFF)
option(ACME_PORTABLE "Link the C/C++ runtime statically so the package runs without extra installs" ON)
if(MSVC AND ACME_PORTABLE)
    # clang-cl: static CRT (/MT), so players need no Visual C++ redistributable.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
if(WIN32)
    add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
endif()

# acme_portable_link(<target>): link the C++ runtime into the executable.
function(acme_portable_link target)
    if(NOT ACME_PORTABLE OR MSVC)
        return()
    endif()
    if(MINGW)
        target_link_options(${target} PRIVATE -static)          # libstdc++, libgcc, winpthread
    else()
        target_link_options(${target} PRIVATE -static-libstdc++ -static-libgcc)
    endif()
endfunction()
option(ACME_SYSTEM_SDL2 "Use the system SDL2 instead of building the pinned release (release builds bundle SDL2)" OFF)

# -----------------------------------------------------------------------------
# XenonRecomp tree (provides XenonAnalyse, XenonRecomp, XenonUtils and simde).
# EXCLUDE_FROM_ALL: the tools are only built when build.sh asks for them, or
# when a target links against them.
# -----------------------------------------------------------------------------
if(NOT EXISTS "${XENONRECOMP_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
        "XenonRecomp not found at ${XENONRECOMP_DIR}.\n"
        "Run ./build.sh (it clones it), or:\n"
        "  git clone --recursive https://github.com/hedge-dev/XenonRecomp tools/XenonRecomp")
endif()
add_subdirectory("${XENONRECOMP_DIR}" "${CMAKE_BINARY_DIR}/XenonRecomp" EXCLUDE_FROM_ALL)

# Helper-address finder (reads the XEX with XenonUtils and prints TOML lines).
add_executable(find_helpers tools/find_helpers/find_helpers.cpp)
target_compile_features(find_helpers PRIVATE cxx_std_20)
target_link_libraries(find_helpers PRIVATE XenonUtils)

# OS layer (memory, files, threads, crash reports): Windows and Linux.
add_library(AcmePlatform STATIC runtime/platform.cpp)
target_include_directories(AcmePlatform PUBLIC "${CMAKE_SOURCE_DIR}")
target_compile_features(AcmePlatform PUBLIC cxx_std_20)
if(WIN32)
    target_link_libraries(AcmePlatform PUBLIC dbghelp)
endif()

# Installer: checks and installs the user's own copy of the game into game/.
add_executable(acme_install tools/installer/acme_install.cpp)
target_compile_features(acme_install PRIVATE cxx_std_20)
target_link_libraries(acme_install PRIVATE XenonUtils AcmePlatform)
set_target_properties(acme_install PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${ACME_BIN_DIR}")
acme_portable_link(acme_install)

# -----------------------------------------------------------------------------
# SDL2: window, game controllers (hot-plug, rumble, Xbox/PlayStation/Switch
# mappings) and keyboard & mouse. Built statically from a pinned, hashed
# release so the downloadable build needs no SDL on the player's machine.
# X11 and Wayland are loaded at run time, so only their headers are needed here.
# -----------------------------------------------------------------------------
if(ACME_SYSTEM_SDL2)
    find_package(SDL2 REQUIRED CONFIG)
    if(TARGET SDL2::SDL2-static)
        set(ACME_SDL2_TARGET SDL2::SDL2-static)
    else()
        set(ACME_SDL2_TARGET SDL2::SDL2)
    endif()
else()
    include(FetchContent)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC_PIC ON CACHE BOOL "" FORCE)
    FetchContent_Declare(SDL2
        URL https://github.com/libsdl-org/SDL/archive/refs/tags/release-2.32.10.tar.gz
        URL_HASH SHA256=03f9d7c191a837525c9cda6406af2f2e48be02b5e7eb03d949cc9f1e9ca41c8b
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(SDL2)
    set(ACME_SDL2_TARGET SDL2::SDL2-static)
endif()

# Controllers + keyboard & mouse. Independent of the generated code, so it
# builds and is tested before codegen.
find_package(Threads REQUIRED)
add_library(AcmeInput STATIC runtime/input/input.cpp)
target_include_directories(AcmeInput PUBLIC "${CMAKE_SOURCE_DIR}")
target_compile_features(AcmeInput PUBLIC cxx_std_20)
target_link_libraries(AcmeInput PUBLIC ${ACME_SDL2_TARGET} tomlplusplus::tomlplusplus Threads::Threads)

#   cmake --build build --target acme_input_test && ./build/acme_input_test
add_executable(acme_input_test EXCLUDE_FROM_ALL tests/input_test.cpp)
target_link_libraries(acme_input_test PRIVATE AcmeInput AcmePlatform)
acme_portable_link(acme_input_test)

# Software Xenos GPU: command processor, shader interpreter, rasteriser,
# EDRAM resolves and texture decoding. Also independent of the generated
# code. Optimised in every configuration: it does the game's pixel work.
file(GLOB ACME_GPU_SOURCES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/runtime/gpu/*.cpp")
add_library(AcmeGpu STATIC ${ACME_GPU_SOURCES})
target_include_directories(AcmeGpu PUBLIC "${CMAKE_SOURCE_DIR}")
target_compile_features(AcmeGpu PUBLIC cxx_std_20)
target_link_libraries(AcmeGpu PUBLIC AcmePlatform Threads::Threads)
if(MSVC)
    target_compile_options(AcmeGpu PRIVATE /O2)
else()
    target_compile_options(AcmeGpu PRIVATE -O2)
endif()

#   cmake --build build --target acme_gpu_test && ./build/acme_gpu_test
add_executable(acme_gpu_test EXCLUDE_FROM_ALL tests/gpu_test.cpp)
target_link_libraries(acme_gpu_test PRIVATE AcmeGpu AcmePlatform)
acme_portable_link(acme_gpu_test)

# -----------------------------------------------------------------------------
# Stage 2: recompiled code + runtime
# -----------------------------------------------------------------------------
if(NOT EXISTS "${ACME_PPC_DIR}/ppc_config.h" OR NOT EXISTS "${ACME_PPC_DIR}/ppc_func_mapping.cpp")
    message(STATUS "[acme] No XenonRecomp output in ${ACME_PPC_DIR} yet: configuring tools only.")
    return()
endif()

include(cmake/ImportStubs.cmake)

file(GLOB ACME_PPC_SOURCES CONFIGURE_DEPENDS "${ACME_PPC_DIR}/ppc_recomp.*.cpp")
list(LENGTH ACME_PPC_SOURCES ACME_PPC_SOURCE_COUNT)
if(ACME_PPC_SOURCE_COUNT EQUAL 0)
    message(FATAL_ERROR "[acme] ${ACME_PPC_DIR} has ppc_config.h but no ppc_recomp.*.cpp. Re-run the codegen pass.")
endif()
message(STATUS "[acme] ${ACME_PPC_SOURCE_COUNT} recompiled translation units found.")

# Weak __imp__* stubs for every kernel/XAM import the XEX references.
# Strong definitions in runtime/kernel/*.cpp override them at link time.
acme_generate_import_stubs(
    "${ACME_PPC_DIR}/ppc_recomp_shared.h"
    "${CMAKE_BINARY_DIR}/generated/import_stubs.cpp")

# Compile flags shared by everything that includes ppc_context.h.
add_library(acme_ppc_flags INTERFACE)
target_include_directories(acme_ppc_flags INTERFACE
    "${ACME_PPC_DIR}"
    "${XENONRECOMP_DIR}/thirdparty/simde")
set(ACME_PPC_COMPILE_FLAGS
    -fno-strict-aliasing
    # The generated code switches MXCSR around FPU/VMX instructions: Clang
    # must not move FP operations across those switches.
    -ffp-model=strict
    -Wno-unused-label
    -Wno-unused-variable
    -Wno-unused-but-set-variable
    -Wno-unused-function
    -Wno-switch
    -Wno-null-arithmetic)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
    if(ACME_NATIVE_ARCH)
        list(APPEND ACME_PPC_COMPILE_FLAGS -march=native)
    else()
        list(APPEND ACME_PPC_COMPILE_FLAGS -march=sandybridge)
    endif()
endif()
if(MSVC)
    # clang-cl takes GCC-style options behind /clang:
    list(TRANSFORM ACME_PPC_COMPILE_FLAGS PREPEND "/clang:")
endif()
target_compile_options(acme_ppc_flags INTERFACE ${ACME_PPC_COMPILE_FLAGS})

# The recompiled game: hundreds of large translation units.
add_library(AcmePPC OBJECT
    ${ACME_PPC_SOURCES}
    "${ACME_PPC_DIR}/ppc_func_mapping.cpp")
target_link_libraries(AcmePPC PUBLIC acme_ppc_flags)
target_compile_features(AcmePPC PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(AcmePPC PRIVATE "/clang:${ACME_PPC_OPT_LEVEL}")
else()
    target_compile_options(AcmePPC PRIVATE ${ACME_PPC_OPT_LEVEL})
endif()

# The runtime: loader, guest memory, kernel/XAM import implementations, mods.
# An OBJECT library so a strong __imp__X here always wins over the weak stub
# (archives would resolve whichever object the linker pulled in first).
add_library(AcmeRuntime OBJECT
    runtime/guest.cpp
    runtime/memory.cpp
    runtime/loader.cpp
    runtime/thread.cpp
    runtime/crash.cpp
    runtime/kernel/objects.cpp
    runtime/kernel/file_io.cpp
    runtime/kernel/sync.cpp
    runtime/kernel/memory_imports.cpp
    runtime/kernel/misc.cpp
    runtime/kernel/xam.cpp
    runtime/kernel/video.cpp
    runtime/hooks/midasm_hooks.cpp
    runtime/mods/sandbox.cpp
    "${CMAKE_BINARY_DIR}/generated/import_stubs.cpp")
target_include_directories(AcmeRuntime PUBLIC
    "${CMAKE_SOURCE_DIR}"
    "${XENONRECOMP_DIR}/XenonUtils/xbox")
target_compile_features(AcmeRuntime PUBLIC cxx_std_20)
target_compile_definitions(AcmeRuntime PUBLIC ACME_TITLE_ID=0x${ACME_TITLE_ID})
target_link_libraries(AcmeRuntime PUBLIC
    acme_ppc_flags XenonUtils AcmeInput AcmeGpu AcmePlatform tomlplusplus::tomlplusplus Threads::Threads ${CMAKE_DL_LIBS})

# Object libraries only hand their objects to direct dependents, so each
# executable lists both AcmePPC and AcmeRuntime.
add_executable(AcmeArsenalRecomp runtime/main.cpp)
target_link_libraries(AcmeArsenalRecomp PRIVATE AcmeRuntime AcmePPC)
# Export symbols so the crash handler's backtrace shows sub_XXXXXXXX names.
set_target_properties(AcmeArsenalRecomp PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${ACME_BIN_DIR}")
if(NOT WIN32)
    # Backtraces show sub_XXXXXXXX names. (Windows executables cannot export
    # that many symbols; there the crash report uses the PDB via DbgHelp.)
    set_target_properties(AcmeArsenalRecomp PROPERTIES ENABLE_EXPORTS ON)
endif()
if(MSVC)
    target_link_options(AcmeArsenalRecomp PRIVATE /STACK:16777216 /DEBUG)
elseif(MINGW)
    target_link_options(AcmeArsenalRecomp PRIVATE -Wl,--stack,16777216)
endif()
acme_portable_link(AcmeArsenalRecomp)

# -----------------------------------------------------------------------------
# Downloadable package: ./package.sh, or
#   cmake --install build --prefix dist/AcmeArsenalRecomp
# The package holds the executable, the installer, configs and docs. It never
# holds game data: players install their own copy with acme_install.
# -----------------------------------------------------------------------------
install(TARGETS AcmeArsenalRecomp acme_install RUNTIME DESTINATION .)
install(FILES config/input.toml config/sandbox.toml DESTINATION config)
install(FILES docs/PLAYING.md docs/CONTROLS.md docs/SANDBOX.md docs/GRAPHICS.md DESTINATION docs)
if(NOT WIN32)
    install(FILES packaging/README.txt DESTINATION .)
endif()
if(WIN32)
    install(FILES packaging/play.bat packaging/install-game.bat DESTINATION .)
    install(FILES packaging/README-windows.txt DESTINATION . RENAME README.txt)
else()
    install(PROGRAMS packaging/play.sh packaging/install-game.sh DESTINATION .)
endif()
install(DIRECTORY DESTINATION game)
install(DIRECTORY DESTINATION userdata)

# Runtime self-test: file I/O and sandbox hooks, no XEX needed.
#   cmake --build build --target acme_selftest && ./build/acme_selftest
add_executable(acme_selftest EXCLUDE_FROM_ALL tests/selftest.cpp)
target_link_libraries(acme_selftest PRIVATE AcmeRuntime AcmePPC)
acme_portable_link(acme_selftest)
