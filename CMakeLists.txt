cmake_minimum_required(VERSION 3.22)
project(gta4_recomp LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(ANDROID)
    add_subdirectory(android/app/src/main/cpp)
    return()
endif()

option(GTA4_BUILD_HOST_PC "Build desktop PC host and smoke_test targets" ON)
option(GTA4_LINK_LIFTED   "Link prebuilt build/lifted/libgta4_lifted_x64.a into gta4_host" ON)
option(GTA4_ENABLE_DXVK   "Enable dxvk-native D3D9 Vulkan backend on desktop host" ON)

set(GTA4_DEPS_X64_DIR   "${CMAKE_CURRENT_SOURCE_DIR}/build/deps_x64")
set(GTA4_ZLIB_INC       "${GTA4_DEPS_X64_DIR}/zlib-ng/include")
set(GTA4_ZLIB_LIB       "${GTA4_DEPS_X64_DIR}/zlib-ng/lib/libz.a")
set(GTA4_OPENAL_INC     "${GTA4_DEPS_X64_DIR}/openal-soft/include")
set(GTA4_OPENAL_DIR     "${GTA4_DEPS_X64_DIR}/openal-soft/lib")
set(GTA4_OPENAL_LIB     "${GTA4_OPENAL_DIR}/libopenal.so")
set(GTA4_FFMPEG_INC     "${GTA4_DEPS_X64_DIR}/ffmpeg/include")
set(GTA4_FFMPEG_DIR     "${GTA4_DEPS_X64_DIR}/ffmpeg/lib")
set(GTA4_DXMATH_INC     "${GTA4_DEPS_X64_DIR}/DirectXMath/Inc")
set(GTA4_DXVK_INC       "${GTA4_DEPS_X64_DIR}/dxvk/include/dxvk")
set(GTA4_DXVK_DIR       "${GTA4_DEPS_X64_DIR}/dxvk/lib")
set(GTA4_DXVK_LIB       "${GTA4_DXVK_DIR}/libdxvk_d3d9.so")

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED sdl2)

set(GTA4_RUNTIME_C_SOURCES
    runtime/core/mem.c
    runtime/core/dispatch.c
    runtime/core/pe_loader.c
    runtime/core/tls_seh.c
    runtime/core/runtime_glue.c
    runtime/vcomp/sched_rp6.c
    runtime/native_overrides/zlib_ng_bridge.c
    runtime/native_overrides/crt_overrides.c
    runtime/d3d9_bridge/d3d9_ctab.c
    runtime/d3d9_bridge/d3d9_shim.c
    runtime/d3d9_bridge/rp6_glyphs.c
    runtime/win32/kernel32_shim.c
    runtime/win32/user32_gdi32_shim.c
    runtime/win32/misc_win32_shim.c
    runtime/win32/crypt_wintrust_ws2_shim.c
    runtime/win32/offline_trilogy_shim.c
    runtime/audio/dsound_openal_shim.c
    runtime/audio/winmm_audio_shim.c
    runtime/audio/wmvcore_ffmpeg_shim.c
    runtime/video/binkw32_ffmpeg_shim.c
    runtime/input/sdl_rp6_input.c
    runtime/input/dinput8_xinput_shim.c
)

set(GTA4_RUNTIME_CXX_SOURCES
    runtime/d3d9_bridge/d3dx9_math.cpp
    runtime/d3d9_bridge/d3dx9_c_bridge.cpp
    runtime/native_overrides/rage_hash_math.cpp
    runtime/native_overrides/rage_font.cpp
    runtime/rage_fixes/rage_fixes.cpp
    runtime/rage_fixes/vfs_hud_scaler.cpp
)

if(GTA4_ENABLE_DXVK AND EXISTS "${GTA4_DXVK_LIB}")
    list(APPEND GTA4_RUNTIME_CXX_SOURCES runtime/d3d9_bridge/dxvk_backend.cpp)
    set(_GTA4_DXVK_ACTIVE TRUE)
else()
    set(_GTA4_DXVK_ACTIVE FALSE)
endif()

add_library(gta4_runtime STATIC
    ${GTA4_RUNTIME_C_SOURCES}
    ${GTA4_RUNTIME_CXX_SOURCES}
)

target_include_directories(gta4_runtime PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/core"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/win32"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/vcomp"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/native_overrides"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/rage_fixes"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/d3d9_bridge"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/d3d9_bridge/sal_compat"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/audio"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/video"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/input"
    "${GTA4_DXMATH_INC}"
    "${GTA4_ZLIB_INC}"
    "${GTA4_OPENAL_INC}"
    "${GTA4_FFMPEG_INC}"
    ${SDL2_INCLUDE_DIRS}
)

if(_GTA4_DXVK_ACTIVE)
    target_compile_definitions(gta4_runtime PUBLIC GTA4_ENABLE_DXVK_NATIVE=1)
    target_include_directories(gta4_runtime PUBLIC "${GTA4_DXVK_INC}")
endif()

find_program(GTA4_LLVM_AR NAMES llvm-ar-18 llvm-ar)
find_program(GTA4_LLVM_RANLIB NAMES llvm-ranlib-18 llvm-ranlib)
find_program(GTA4_LLD NAMES ld.lld lld)
set(_GTA4_HOST_LTO_FLAG "")
set(_GTA4_HOST_LTO_LINK "")
if(CMAKE_C_COMPILER_ID MATCHES "Clang" AND GTA4_LLVM_AR AND GTA4_LLD)
    set(CMAKE_AR "${GTA4_LLVM_AR}")
    set(CMAKE_C_COMPILER_AR "${GTA4_LLVM_AR}")
    set(CMAKE_CXX_COMPILER_AR "${GTA4_LLVM_AR}")
    if(GTA4_LLVM_RANLIB)
        set(CMAKE_RANLIB "${GTA4_LLVM_RANLIB}")
        set(CMAKE_C_COMPILER_RANLIB "${GTA4_LLVM_RANLIB}")
        set(CMAKE_CXX_COMPILER_RANLIB "${GTA4_LLVM_RANLIB}")
    endif()
    set(_GTA4_HOST_LTO_FLAG -flto=thin)
    set(_GTA4_HOST_LTO_LINK "-flto=thin" "-fuse-ld=lld")
endif()

set(_GTA4_OPT_FLAGS
    -O3
    -g
    -fomit-frame-pointer
    -fno-math-errno
    -fno-trapping-math
    -fstrict-aliasing
    -ftls-model=initial-exec
    -ffunction-sections
    -fdata-sections
    ${_GTA4_HOST_LTO_FLAG}
    -Wall
    -Wextra
    -Wno-unused-parameter
)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    list(APPEND _GTA4_OPT_FLAGS -march=x86-64-v3)
endif()

target_compile_options(gta4_runtime PRIVATE ${_GTA4_OPT_FLAGS})

set(_GTA4_FFMPEG_LIBS
    "${GTA4_FFMPEG_DIR}/libavformat.a"
    "${GTA4_FFMPEG_DIR}/libavcodec.a"
    "${GTA4_FFMPEG_DIR}/libswresample.a"
    "${GTA4_FFMPEG_DIR}/libswscale.a"
    "${GTA4_FFMPEG_DIR}/libavutil.a"
)

target_link_libraries(gta4_runtime PUBLIC
    "${GTA4_OPENAL_LIB}"
    ${_GTA4_FFMPEG_LIBS}
    "${GTA4_ZLIB_LIB}"
    ${SDL2_LIBRARIES}
    Threads::Threads
    m
    dl
)

if(_GTA4_DXVK_ACTIVE)
    target_link_libraries(gta4_runtime PUBLIC "${GTA4_DXVK_LIB}")
endif()

target_link_options(gta4_runtime INTERFACE "-Wl,-u,gta4_wire_subsystem_hooks")

set(_GTA4_RPATH "${GTA4_DXVK_DIR}:${GTA4_OPENAL_DIR}")

if(GTA4_BUILD_HOST_PC)
    add_executable(smoke_test host_pc/smoke_test.c)
    target_compile_options(smoke_test PRIVATE ${_GTA4_OPT_FLAGS})
    target_link_options(smoke_test PRIVATE ${_GTA4_HOST_LTO_LINK} "-Wl,--gc-sections" "-Wl,-rpath,${_GTA4_RPATH}")
    target_link_libraries(smoke_test PRIVATE gta4_runtime)

    set(GTA4_LIFTED_ARCHIVE "${CMAKE_CURRENT_SOURCE_DIR}/build/lifted/libgta4_lifted_x64.a")
    if(GTA4_LINK_LIFTED AND EXISTS "${GTA4_LIFTED_ARCHIVE}")
        add_executable(gta4_host host_pc/main.c)
        target_compile_options(gta4_host PRIVATE ${_GTA4_OPT_FLAGS})
        target_link_options(gta4_host PRIVATE ${_GTA4_HOST_LTO_LINK} "-Wl,--gc-sections" "-rdynamic" "-Wl,-rpath,${_GTA4_RPATH}")
        target_link_libraries(gta4_host PRIVATE
            "-Wl,--start-group"
            "${GTA4_LIFTED_ARCHIVE}"
            gta4_runtime
            "-Wl,--end-group"
        )
    endif()
endif()
