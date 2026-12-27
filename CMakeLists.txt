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
option(GTA4_ENABLE_VK_ADRENO_HOST "Enable Y700 Adreno 840 Vulkan 1.4 backend on Linux/WSL2 host" ON)
set(GTA4_PGO_MODE "OFF" CACHE STRING "LLVM PGO mode: OFF, GEN, or USE")
set(GTA4_PGO_PROFILE_DIR "/tmp/gta4_pgo_raw" CACHE PATH "Directory for PGO .profraw outputs (GEN mode)")
set(GTA4_PGO_PROFDATA "${CMAKE_CURRENT_SOURCE_DIR}/build/pgo/gta4_m4.profdata" CACHE FILEPATH "Merged .profdata path (USE mode)")
set(GTA4_SANITIZER "" CACHE STRING "Optional Clang sanitizer: OFF, thread, or address")

string(TOLOWER "${GTA4_SANITIZER}" _GTA4_SANITIZER_LOWER)
set(_GTA4_SAN_COMPILE_FLAGS "")
set(_GTA4_SAN_LINK_FLAGS "")
if(_GTA4_SANITIZER_LOWER STREQUAL "" OR _GTA4_SANITIZER_LOWER STREQUAL "off" OR _GTA4_SANITIZER_LOWER STREQUAL "none")
    # Default: no sanitizer instrumentation
elseif(_GTA4_SANITIZER_LOWER STREQUAL "thread")
    set(_GTA4_SAN_COMPILE_FLAGS "-fsanitize=thread" "-fno-omit-frame-pointer")
    set(_GTA4_SAN_LINK_FLAGS "-fsanitize=thread")
elseif(_GTA4_SANITIZER_LOWER STREQUAL "address")
    set(_GTA4_SAN_COMPILE_FLAGS "-fsanitize=address" "-fno-omit-frame-pointer")
    set(_GTA4_SAN_LINK_FLAGS "-fsanitize=address")
else()
    message(FATAL_ERROR "Invalid GTA4_SANITIZER='${GTA4_SANITIZER}' (expected OFF, thread, or address)")
endif()

string(TOUPPER "${GTA4_PGO_MODE}" _GTA4_PGO_MODE_UPPER)
set(_GTA4_PGO_COMPILE_FLAGS "")
set(_GTA4_PGO_LINK_FLAGS "")
if(_GTA4_PGO_MODE_UPPER STREQUAL "GEN")
    set(_GTA4_PGO_COMPILE_FLAGS
        "-DGTA4_PGO_INSTRUMENT=1"
        "-fprofile-generate=${GTA4_PGO_PROFILE_DIR}"
        "-fprofile-update=atomic"
    )
    set(_GTA4_PGO_LINK_FLAGS
        "-fprofile-generate=${GTA4_PGO_PROFILE_DIR}"
        "-fprofile-update=atomic"
    )
elseif(_GTA4_PGO_MODE_UPPER STREQUAL "USE")
    if(NOT EXISTS "${GTA4_PGO_PROFDATA}")
        message(FATAL_ERROR "GTA4_PGO_MODE=USE requires existing GTA4_PGO_PROFDATA: ${GTA4_PGO_PROFDATA}")
    endif()
    set(_GTA4_PGO_COMPILE_FLAGS
        "-fprofile-use=${GTA4_PGO_PROFDATA}"
        "-Wno-profile-instr-out-of-date"
        "-Wno-profile-instr-unprofiled"
        "-Wno-backend-plugin"
    )
    set(_GTA4_PGO_LINK_FLAGS
        "-fprofile-use=${GTA4_PGO_PROFDATA}"
        "-Wno-profile-instr-out-of-date"
        "-Wno-profile-instr-unprofiled"
        "-Wno-backend-plugin"
    )
elseif(NOT _GTA4_PGO_MODE_UPPER STREQUAL "OFF")
    message(FATAL_ERROR "Invalid GTA4_PGO_MODE='${GTA4_PGO_MODE}' (expected OFF, GEN, or USE)")
endif()

if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 20)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
    set(GTA4_BREW_PREFIX "/opt/homebrew" CACHE PATH "Homebrew prefix on Apple Silicon")
    if(EXISTS "${GTA4_BREW_PREFIX}/lib/pkgconfig")
        set(_GTA4_OLD_PKG_CONFIG "$ENV{PKG_CONFIG_PATH}")
        set(ENV{PKG_CONFIG_PATH} "${GTA4_BREW_PREFIX}/lib/pkgconfig:${GTA4_BREW_PREFIX}/opt/sdl2/lib/pkgconfig:${GTA4_BREW_PREFIX}/opt/ffmpeg/lib/pkgconfig:${GTA4_BREW_PREFIX}/opt/openal-soft/lib/pkgconfig:${_GTA4_OLD_PKG_CONFIG}")
    endif()
    set(GTA4_DEPS_MAC_DIR   "${CMAKE_CURRENT_SOURCE_DIR}/build/deps_mac")
    set(GTA4_ZLIB_INC       "${GTA4_DEPS_MAC_DIR}/zlib-ng/include")
    set(GTA4_ZLIB_LIB       "${GTA4_DEPS_MAC_DIR}/zlib-ng/lib/libz.a")
    set(GTA4_OPENAL_INC     "${GTA4_BREW_PREFIX}/opt/openal-soft/include")
    set(GTA4_OPENAL_DIR     "${GTA4_BREW_PREFIX}/opt/openal-soft/lib")
    set(GTA4_OPENAL_LIB     "${GTA4_OPENAL_DIR}/libopenal.dylib")
    set(GTA4_DXMATH_INC     "${GTA4_DEPS_MAC_DIR}/DirectXMath/Inc")
    set(GTA4_DXVK_INC       "${GTA4_DEPS_MAC_DIR}/dxvk/include/dxvk")
    set(GTA4_DXVK_DIR       "${GTA4_DEPS_MAC_DIR}/dxvk/lib")
    set(GTA4_DXVK_LIB       "${GTA4_DXVK_DIR}/libdxvk_d3d9.dylib")
else()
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
endif()

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED sdl2)
if(APPLE)
    pkg_check_modules(FFMPEG REQUIRED libavformat libavcodec libswresample libswscale libavutil)
    set(GTA4_FFMPEG_INC ${FFMPEG_INCLUDE_DIRS})
endif()

set(GTA4_RUNTIME_C_SOURCES
    runtime/core/mem.c
    runtime/core/dispatch.c
    runtime/core/flight_recorder.c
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
    runtime/qa/qa_autopilot.c
)

set(GTA4_RUNTIME_CXX_SOURCES
    runtime/d3d9_bridge/d3dx9_math.cpp
    runtime/d3d9_bridge/d3dx9_c_bridge.cpp
    runtime/native_overrides/rage_hash_math.cpp
    runtime/native_overrides/rage_font.cpp
    runtime/native_overrides/rage_hotspots_neon.cpp
    runtime/native_overrides/rage_vis_neon.cpp
    runtime/native_overrides/rage_phys_aud_neon.cpp
    runtime/rage_fixes/rage_fixes.cpp
    runtime/rage_fixes/vfs_hud_scaler.cpp
)
set_source_files_properties(
    runtime/native_overrides/rage_hash_math.cpp
    runtime/native_overrides/rage_font.cpp
    runtime/native_overrides/rage_hotspots_neon.cpp
    runtime/native_overrides/rage_vis_neon.cpp
    runtime/native_overrides/rage_phys_aud_neon.cpp
    PROPERTIES COMPILE_OPTIONS "-fno-strict-aliasing"
)

if(GTA4_ENABLE_DXVK AND EXISTS "${GTA4_DXVK_LIB}")
    list(APPEND GTA4_RUNTIME_CXX_SOURCES runtime/d3d9_bridge/dxvk_backend.cpp)
    set(_GTA4_DXVK_ACTIVE TRUE)
else()
    set(_GTA4_DXVK_ACTIVE FALSE)
endif()

set(_GTA4_VK_ADRENO_HOST_ACTIVE FALSE)
set(_GTA4_Y700_SIM_KIT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../y700-sim-kit")
if(NOT APPLE AND NOT ANDROID AND GTA4_ENABLE_VK_ADRENO_HOST)
    list(APPEND GTA4_RUNTIME_CXX_SOURCES
        runtime/d3d9_bridge/sm3_ir.cpp
        runtime/d3d9_bridge/vulkan_shader_spv.cpp
        runtime/d3d9_bridge/vulkan_adreno_core.cpp
        runtime/d3d9_bridge/vulkan_adreno_ops.cpp
    )
    set(_GTA4_VK_ADRENO_HOST_ACTIVE TRUE)
    if(EXISTS "${_GTA4_Y700_SIM_KIT_DIR}/src/y700_sim.c")
        list(APPEND GTA4_RUNTIME_C_SOURCES "${_GTA4_Y700_SIM_KIT_DIR}/src/y700_sim.c")
    endif()
endif()

if(APPLE)
    list(APPEND GTA4_RUNTIME_CXX_SOURCES
        runtime/d3d9_bridge/metal_shader.cpp
        runtime/d3d9_bridge/metal_backend.mm
    )
    set_source_files_properties(runtime/d3d9_bridge/metal_backend.mm
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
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
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/qa"
    "${GTA4_DXMATH_INC}"
    "${GTA4_ZLIB_INC}"
    "${GTA4_OPENAL_INC}"
    ${GTA4_FFMPEG_INC}
    ${SDL2_INCLUDE_DIRS}
)

if(_GTA4_DXVK_ACTIVE)
    target_compile_definitions(gta4_runtime PUBLIC GTA4_ENABLE_DXVK_NATIVE=1)
    target_include_directories(gta4_runtime PUBLIC "${GTA4_DXVK_INC}")
endif()

if(_GTA4_VK_ADRENO_HOST_ACTIVE)
    target_compile_definitions(gta4_runtime PUBLIC GTA4_ENABLE_VULKAN_BACKEND=1 GTA4_VK_SDL2_WSI=1)
    if(EXISTS "${_GTA4_Y700_SIM_KIT_DIR}/include/y700_sim.h")
        target_compile_definitions(gta4_runtime PUBLIC GTA4_HAVE_Y700_SIM_KIT=1)
        target_include_directories(gta4_runtime PUBLIC "${_GTA4_Y700_SIM_KIT_DIR}/include")
    endif()
endif()

if(APPLE)
    target_compile_definitions(gta4_runtime PUBLIC GTA4_ENABLE_METAL_BACKEND=1)
endif()
target_compile_definitions(gta4_runtime PRIVATE GTA4_D3D9_CONST_STATS=1)

if(APPLE)
    if(_GTA4_SAN_COMPILE_FLAGS)
        set(_GTA4_HOST_LTO_FLAG "")
        set(_GTA4_HOST_LTO_LINK "")
    else()
        set(_GTA4_HOST_LTO_FLAG -flto=thin)
        set(_GTA4_HOST_LTO_LINK -flto=thin)
    endif()
    set(_GTA4_OPT_FLAGS
        -O3
        -g
        -mcpu=apple-m4
        -fomit-frame-pointer
        -fno-math-errno
        -fno-trapping-math
        -fstrict-aliasing
        -ftls-model=initial-exec
        -ffunction-sections
        -fdata-sections
        ${_GTA4_HOST_LTO_FLAG}
        ${_GTA4_SAN_COMPILE_FLAGS}
        -Wall
        -Wextra
        -Wno-unused-parameter
    )
else()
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
        if(NOT _GTA4_SAN_COMPILE_FLAGS)
            set(_GTA4_HOST_LTO_FLAG -flto=thin)
            set(_GTA4_HOST_LTO_LINK "-flto=thin" "-fuse-ld=lld")
        else()
            set(_GTA4_HOST_LTO_LINK "-fuse-ld=lld")
        endif()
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
        ${_GTA4_SAN_COMPILE_FLAGS}
        -Wall
        -Wextra
        -Wno-unused-parameter
    )
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        list(APPEND _GTA4_OPT_FLAGS -march=x86-64-v3)
    endif()
endif()

target_compile_options(gta4_runtime PRIVATE ${_GTA4_OPT_FLAGS} ${_GTA4_PGO_COMPILE_FLAGS})

if(APPLE)
    target_link_directories(gta4_runtime PUBLIC
        ${FFMPEG_LIBRARY_DIRS}
        ${SDL2_LIBRARY_DIRS}
    )
    target_link_libraries(gta4_runtime PUBLIC
        "${GTA4_OPENAL_LIB}"
        ${FFMPEG_LINK_LIBRARIES}
        "${GTA4_ZLIB_LIB}"
        ${SDL2_LINK_LIBRARIES}
        ${SDL2_LDFLAGS_OTHER}
        Threads::Threads
        "-Wl,-framework,Metal"
        "-Wl,-framework,MetalFX"
        "-Wl,-framework,QuartzCore"
        "-Wl,-framework,Foundation"
        "-Wl,-framework,AppKit"
    )
else()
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
endif()

if(_GTA4_DXVK_ACTIVE)
    target_link_libraries(gta4_runtime PUBLIC "${GTA4_DXVK_LIB}")
endif()

if(APPLE)
    target_link_options(gta4_runtime INTERFACE "-Wl,-u,_gta4_wire_subsystem_hooks" "-Wl,-u,_gta4_fr_init")
else()
    target_link_options(gta4_runtime INTERFACE "-Wl,-u,gta4_wire_subsystem_hooks" "-Wl,-u,gta4_fr_init")
endif()
if(_GTA4_PGO_LINK_FLAGS)
    target_link_options(gta4_runtime INTERFACE ${_GTA4_PGO_LINK_FLAGS})
endif()
if(_GTA4_SAN_LINK_FLAGS)
    target_link_options(gta4_runtime INTERFACE ${_GTA4_SAN_LINK_FLAGS})
endif()

set(_GTA4_RPATH "${GTA4_DXVK_DIR}:${GTA4_OPENAL_DIR}")

if(GTA4_BUILD_HOST_PC)
    add_executable(smoke_test host_pc/smoke_test.c)
    target_compile_options(smoke_test PRIVATE ${_GTA4_OPT_FLAGS} ${_GTA4_PGO_COMPILE_FLAGS})
    if(APPLE)
        set(_GTA4_MAC_RPATHS
            "-Wl,-rpath,${GTA4_DXVK_DIR}"
            "-Wl,-rpath,${GTA4_OPENAL_DIR}"
            "-Wl,-rpath,${GTA4_BREW_PREFIX}/lib"
        )
        set(_GTA4_MAC_WEAK_RAGE_FONT
            "-Wl,-U,_L_012AF0F0_orig"
            "-Wl,-U,_L_012B2BB0_orig"
            "-Wl,-U,_L_012AF920_orig"
            "-Wl,-U,_L_012A00A0_orig"
            "-Wl,-U,_L_012AC7C0_orig"
            "-Wl,-U,_L_012ABDE0_orig"
            "-Wl,-U,_L_012AC1E0_orig"
            "-Wl,-U,_L_012AC6C0_orig"
            "-Wl,-U,_L_012B1140_orig"
            "-Wl,-U,_L_012AC150"
            "-Wl,-U,_L_00DB55C0_orig"
            "-Wl,-U,_L_010334F0_orig"
            "-Wl,-U,_gta4_font_set_hud_draw_cb"
            "-Wl,-U,_L_01241F50_orig"
            "-Wl,-U,_L_00FC7870_orig"
            "-Wl,-U,_L_01212AC0_orig"
            "-Wl,-U,_L_00FCAFD0_orig"
            "-Wl,-U,_L_01184450_orig"
            "-Wl,-U,_L_014E58E0_orig"
            "-Wl,-U,_L_01236EB0_orig"
            "-Wl,-U,_L_00DD4C50_orig"
            "-Wl,-U,_L_01483640_orig"
            "-Wl,-U,_L_00FD5180_orig"
            "-Wl,-U,_L_01583280_orig"
            "-Wl,-U,_L_012402B0_orig"
            "-Wl,-U,_L_01492D30_orig"
            "-Wl,-U,_L_00F95C10_orig"
            "-Wl,-U,_L_01241830_orig"
            "-Wl,-U,_L_0121FC40_orig"
            "-Wl,-U,_L_00DF6BE0_orig"
            "-Wl,-U,_L_00FCB8B0_orig"
            "-Wl,-U,_L_01228280_orig"
            "-Wl,-U,_L_00FD6E50_orig"
            "-Wl,-U,_L_00FCAA40_orig"
            "-Wl,-U,_L_01213BD0_orig"
            "-Wl,-U,_L_010BFF30_orig"
            "-Wl,-U,_L_012096C0_orig"
            "-Wl,-U,_L_0147E600_orig"
            "-Wl,-U,_L_012E3A90_orig"
            "-Wl,-U,_L_012E2080_orig"
            "-Wl,-U,_L_01028950_orig"
            "-Wl,-U,_L_010C2B60_orig"
            "-Wl,-U,_L_01227440_orig"
            "-Wl,-U,_L_01352710_orig"
            "-Wl,-U,_L_00DC0BF0_orig"
            "-Wl,-U,_L_012B5290_orig"
            "-Wl,-U,_L_012B8AC0_orig"
            "-Wl,-U,_L_012BBB50_orig"
            "-Wl,-U,_L_012BD2D0_orig"
            "-Wl,-U,_L_012BE2A0_orig"
            "-Wl,-U,_L_014E9420_orig"
            "-Wl,-U,_L_014E9690_orig"
            "-Wl,-U,_L_016E18D0_orig"
            "-Wl,-U,_L_016F8730_orig"
            "-Wl,-U,_L_016F8BC0_orig"
            "-Wl,-U,_L_01706C10_orig"
            "-Wl,-U,_L_01707130_orig"
            "-Wl,-U,_L_00F3DB20_orig"
            "-Wl,-U,_L_013C2530_orig"
            "-Wl,-U,_L_0146BA40_orig"
            "-Wl,-U,_L_014743A0_orig"
            "-Wl,-U,_L_01475CB0_orig"
            "-Wl,-U,_L_01475D70_orig"
            "-Wl,-U,_L_014767A0_orig"
            "-Wl,-U,_L_014777F0_orig"
            "-Wl,-U,_L_01477990_orig"
            "-Wl,-U,_L_01478680_orig"
            "-Wl,-U,_L_01479260_orig"
            "-Wl,-U,_L_01479400_orig"
            "-Wl,-U,_L_014934E0_orig"
            "-Wl,-U,_L_01493D30_orig"
            "-Wl,-U,_L_00D9E020_orig"
            "-Wl,-U,_L_00D9E1A0_orig"
            "-Wl,-U,_L_0101FE90_orig"
            "-Wl,-U,_L_01153270_orig"
            "-Wl,-U,_L_01199040_orig"
            "-Wl,-U,_L_01617B00_orig"
            "-Wl,-U,_L_011FD0A0_orig"
            "-Wl,-U,_L_0121B280_orig"
            "-Wl,-U,_L_01225A00_orig"
            "-Wl,-U,_L_0123DB80_orig"
            "-Wl,-U,_L_0123F600_orig"
            "-Wl,-U,_L_01242A50_orig"
            "-Wl,-U,_L_01290780"
            "-Wl,-U,_L_01352F50"
            "-Wl,-U,_L_01472520"
            "-Wl,-U,_L_01493B40"
            "-Wl,-U,_L_017894F9"
            "-Wl,-U,_L_0178B24D"
            "-Wl,-U,_L_00D936A0"
            "-Wl,-U,_L_00D965E0"
            "-Wl,-U,_L_00D9CE60"
            "-Wl,-U,_L_0112C940"
            "-Wl,-U,_L_01198FA0"
            "-Wl,-U,_L_011A80C0"
            "-Wl,-U,_L_011A8530"
            "-Wl,-U,_L_011FCBE0"
            "-Wl,-U,_L_011FCCD0"
            "-Wl,-U,_L_011FCEA0"
            "-Wl,-U,_L_011FD070"
            "-Wl,-U,_L_012214F0"
            "-Wl,-U,_L_01236DA0"
            "-Wl,-U,_L_01238020"
            "-Wl,-U,_L_01238340"
            "-Wl,-U,_L_012384A0"
            "-Wl,-U,_L_01238550"
            "-Wl,-U,_L_0123B680"
            "-Wl,-U,_L_0123BC70"
            "-Wl,-U,_L_01240900"
            "-Wl,-U,_L_01240C80"
            "-Wl,-U,_L_0141E5F0"
            "-Wl,-U,_L_0159A800"
            "-Wl,-U,_L_01617010"
            "-Wl,-U,_L_01617F40"
            "-Wl,-U,_L_01789E88"
            "-Wl,-U,_L_0139D720"
            "-Wl,-U,_L_01744F00"
            "-Wl,-U,_L_00DBEBE0"
            "-Wl,-U,_L_00DEDF60"
            "-Wl,-U,_L_0126DE00"
            "-Wl,-U,_L_01268F70_orig"
            "-Wl,-U,_L_01491AB0_orig"
            "-Wl,-U,_gta4_d3d9_begin_ui_phase"
        )
        set(_GTA4_MAC_STRONG_LIFTED_SYMS
            "-Wl,-u,_L_012AF0F0_orig"
            "-Wl,-u,_L_012B2BB0_orig"
            "-Wl,-u,_L_012AF920_orig"
            "-Wl,-u,_L_012A00A0_orig"
            "-Wl,-u,_L_012AC7C0_orig"
            "-Wl,-u,_L_012ABDE0_orig"
            "-Wl,-u,_L_012AC1E0_orig"
            "-Wl,-u,_L_012AC6C0_orig"
            "-Wl,-u,_L_012B1140_orig"
            "-Wl,-u,_L_012AC150"
            "-Wl,-u,_L_01241F50_orig"
            "-Wl,-u,_L_00FC7870_orig"
            "-Wl,-u,_L_01212AC0_orig"
            "-Wl,-u,_L_00FCAFD0_orig"
            "-Wl,-u,_L_01184450_orig"
            "-Wl,-u,_L_014E58E0_orig"
            "-Wl,-u,_L_01236EB0_orig"
            "-Wl,-u,_L_00DD4C50_orig"
            "-Wl,-u,_L_01483640_orig"
            "-Wl,-u,_L_00FD5180_orig"
            "-Wl,-u,_L_01583280_orig"
            "-Wl,-u,_L_012402B0_orig"
            "-Wl,-u,_L_01492D30_orig"
            "-Wl,-u,_L_00F95C10_orig"
            "-Wl,-u,_L_01241830_orig"
            "-Wl,-u,_L_0121FC40_orig"
            "-Wl,-u,_L_00DF6BE0_orig"
            "-Wl,-u,_L_00FCB8B0_orig"
            "-Wl,-u,_L_01228280_orig"
            "-Wl,-u,_L_00FD6E50_orig"
            "-Wl,-u,_L_00FCAA40_orig"
            "-Wl,-u,_L_01213BD0_orig"
            "-Wl,-u,_L_010BFF30_orig"
            "-Wl,-u,_L_012096C0_orig"
            "-Wl,-u,_L_0147E600_orig"
            "-Wl,-u,_L_012E3A90_orig"
            "-Wl,-u,_L_012E2080_orig"
            "-Wl,-u,_L_01028950_orig"
            "-Wl,-u,_L_010C2B60_orig"
            "-Wl,-u,_L_01227440_orig"
            "-Wl,-u,_L_01352710_orig"
            "-Wl,-u,_L_00DC0BF0_orig"
            "-Wl,-u,_L_01268F70_orig"
            "-Wl,-u,_L_012B5290_orig"
            "-Wl,-u,_L_012B8AC0_orig"
            "-Wl,-u,_L_012BBB50_orig"
            "-Wl,-u,_L_012BD2D0_orig"
            "-Wl,-u,_L_012BE2A0_orig"
            "-Wl,-u,_L_01491AB0_orig"
            "-Wl,-u,_L_014E9420_orig"
            "-Wl,-u,_L_014E9690_orig"
            "-Wl,-u,_L_016E18D0_orig"
            "-Wl,-u,_L_016F8730_orig"
            "-Wl,-u,_L_016F8BC0_orig"
            "-Wl,-u,_L_01706C10_orig"
            "-Wl,-u,_L_01707130_orig"
            "-Wl,-u,_L_00F3DB20_orig"
            "-Wl,-u,_L_013C2530_orig"
            "-Wl,-u,_L_0146BA40_orig"
            "-Wl,-u,_L_014743A0_orig"
            "-Wl,-u,_L_01475CB0_orig"
            "-Wl,-u,_L_01475D70_orig"
            "-Wl,-u,_L_014767A0_orig"
            "-Wl,-u,_L_014777F0_orig"
            "-Wl,-u,_L_01477990_orig"
            "-Wl,-u,_L_01478680_orig"
            "-Wl,-u,_L_01479260_orig"
            "-Wl,-u,_L_01479400_orig"
            "-Wl,-u,_L_014934E0_orig"
            "-Wl,-u,_L_01493D30_orig"
            "-Wl,-u,_L_00D9E020_orig"
            "-Wl,-u,_L_00D9E1A0_orig"
            "-Wl,-u,_L_0101FE90_orig"
            "-Wl,-u,_L_01153270_orig"
            "-Wl,-u,_L_01199040_orig"
            "-Wl,-u,_L_01617B00_orig"
            "-Wl,-u,_L_011FD0A0_orig"
            "-Wl,-u,_L_0121B280_orig"
            "-Wl,-u,_L_01225A00_orig"
            "-Wl,-u,_L_0123DB80_orig"
            "-Wl,-u,_L_0123F600_orig"
            "-Wl,-u,_L_01242A50_orig"
            "-Wl,-u,_L_01290780"
            "-Wl,-u,_L_01352F50"
            "-Wl,-u,_L_01472520"
            "-Wl,-u,_L_01493B40"
            "-Wl,-u,_L_017894F9"
            "-Wl,-u,_L_0178B24D"
            "-Wl,-u,_L_00D936A0"
            "-Wl,-u,_L_00D965E0"
            "-Wl,-u,_L_00D9CE60"
            "-Wl,-u,_L_0112C940"
            "-Wl,-u,_L_01198FA0"
            "-Wl,-u,_L_011A80C0"
            "-Wl,-u,_L_011A8530"
            "-Wl,-u,_L_011FCBE0"
            "-Wl,-u,_L_011FCCD0"
            "-Wl,-u,_L_011FCEA0"
            "-Wl,-u,_L_011FD070"
            "-Wl,-u,_L_012214F0"
            "-Wl,-u,_L_01236DA0"
            "-Wl,-u,_L_01238020"
            "-Wl,-u,_L_01238340"
            "-Wl,-u,_L_012384A0"
            "-Wl,-u,_L_01238550"
            "-Wl,-u,_L_0123B680"
            "-Wl,-u,_L_0123BC70"
            "-Wl,-u,_L_01240900"
            "-Wl,-u,_L_01240C80"
            "-Wl,-u,_L_0141E5F0"
            "-Wl,-u,_L_0159A800"
            "-Wl,-u,_L_01617010"
            "-Wl,-u,_L_01617F40"
            "-Wl,-u,_L_01789E88"
            "-Wl,-u,_L_00DBEBE0"
            "-Wl,-u,_L_00DEDF60"
        )
        target_link_options(smoke_test PRIVATE
            ${_GTA4_HOST_LTO_LINK}
            "-Wl,-dead_strip"
            "-Wl,-export_dynamic"
            "-Wl,-force_load,$<TARGET_FILE:gta4_runtime>"
            ${_GTA4_MAC_RPATHS}
            ${_GTA4_MAC_WEAK_RAGE_FONT}
        )
        target_link_libraries(smoke_test PRIVATE gta4_runtime)

        add_executable(d3d9_api_telem_test tests/d3d9_api_telem_test.c)
        target_include_directories(d3d9_api_telem_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
        )
        target_compile_options(d3d9_api_telem_test PRIVATE ${_GTA4_OPT_FLAGS} ${_GTA4_PGO_COMPILE_FLAGS})
        target_link_options(d3d9_api_telem_test PRIVATE
            ${_GTA4_HOST_LTO_LINK}
            "-Wl,-dead_strip"
            "-Wl,-export_dynamic"
            "-Wl,-force_load,$<TARGET_FILE:gta4_runtime>"
            ${_GTA4_MAC_RPATHS}
            ${_GTA4_MAC_WEAK_RAGE_FONT}
        )
        target_link_libraries(d3d9_api_telem_test PRIVATE gta4_runtime)

        add_executable(gta4_metal_selftest tests/gta4_metal_selftest.cpp)
        target_include_directories(gta4_metal_selftest PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
        )
        target_compile_options(gta4_metal_selftest PRIVATE ${_GTA4_OPT_FLAGS} ${_GTA4_PGO_COMPILE_FLAGS})
        target_link_options(gta4_metal_selftest PRIVATE
            ${_GTA4_HOST_LTO_LINK}
            "-Wl,-dead_strip"
            "-Wl,-export_dynamic"
            "-Wl,-force_load,$<TARGET_FILE:gta4_runtime>"
            ${_GTA4_MAC_RPATHS}
            ${_GTA4_MAC_WEAK_RAGE_FONT}
        )
        target_link_libraries(gta4_metal_selftest PRIVATE gta4_runtime)

        add_executable(precompile_metal_shaders
            tools/macos/precompile_metal_shaders.mm
            runtime/d3d9_bridge/metal_shader.cpp
        )
        set_source_files_properties(tools/macos/precompile_metal_shaders.mm
            PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_include_directories(precompile_metal_shaders PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/d3d9_bridge"
        )
        target_compile_options(precompile_metal_shaders PRIVATE ${_GTA4_OPT_FLAGS})
        target_link_options(precompile_metal_shaders PRIVATE
            ${_GTA4_HOST_LTO_LINK}
            ${_GTA4_SAN_LINK_FLAGS}
            "-Wl,-dead_strip"
            ${_GTA4_MAC_RPATHS}
        )
        target_link_libraries(precompile_metal_shaders PRIVATE
            "-Wl,-framework,Metal"
            "-Wl,-framework,Foundation"
            Threads::Threads
        )

        set(GTA4_LIFTED_ARCHIVE "${CMAKE_CURRENT_SOURCE_DIR}/build/macos_arm64/libgta4_lifted_macos_arm64.a" CACHE FILEPATH "Path to lifted macOS arm64 static archive")
        if(GTA4_LINK_LIFTED AND EXISTS "${GTA4_LIFTED_ARCHIVE}")
            add_executable(gta4_host host_pc/main.c)
            target_compile_options(gta4_host PRIVATE ${_GTA4_OPT_FLAGS} ${_GTA4_PGO_COMPILE_FLAGS})
            target_link_options(gta4_host PRIVATE
                ${_GTA4_HOST_LTO_LINK}
                "-Wl,-dead_strip"
                "-Wl,-export_dynamic"
                "-Wl,-force_load,$<TARGET_FILE:gta4_runtime>"
                ${_GTA4_MAC_RPATHS}
                ${_GTA4_MAC_STRONG_LIFTED_SYMS}
                "-Wl,-U,_L_0139D720"
                "-Wl,-U,_gta4_d3d9_begin_ui_phase"
            )
            target_link_libraries(gta4_host PRIVATE
                "${GTA4_LIFTED_ARCHIVE}"
                gta4_runtime
            )

            add_executable(gta4_neon_override_test tests/gta4_neon_override_test.cpp)
            target_include_directories(gta4_neon_override_test PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
            )
            target_compile_options(gta4_neon_override_test PRIVATE ${_GTA4_OPT_FLAGS} ${_GTA4_PGO_COMPILE_FLAGS})
            target_link_options(gta4_neon_override_test PRIVATE
                ${_GTA4_HOST_LTO_LINK}
                "-Wl,-dead_strip"
                "-Wl,-export_dynamic"
                "-Wl,-force_load,$<TARGET_FILE:gta4_runtime>"
                ${_GTA4_MAC_RPATHS}
                ${_GTA4_MAC_STRONG_LIFTED_SYMS}
                "-Wl,-U,_L_0139D720"
                "-Wl,-U,_L_00DB55C0_orig"
                "-Wl,-U,_L_010334F0_orig"
                "-Wl,-U,_gta4_font_set_hud_draw_cb"
                "-Wl,-U,_gta4_d3d9_begin_ui_phase"
            )
            target_link_libraries(gta4_neon_override_test PRIVATE
                "${GTA4_LIFTED_ARCHIVE}"
                gta4_runtime
            )
        endif()
    else()
        target_link_options(smoke_test PRIVATE ${_GTA4_HOST_LTO_LINK} "-Wl,--gc-sections" "-Wl,-rpath,${_GTA4_RPATH}")
        target_link_libraries(smoke_test PRIVATE gta4_runtime)

        set(GTA4_LIFTED_ARCHIVE "${CMAKE_CURRENT_SOURCE_DIR}/build/lifted/libgta4_lifted_x64.a" CACHE FILEPATH "Path to lifted x64 static archive")
        if(GTA4_LINK_LIFTED AND EXISTS "${GTA4_LIFTED_ARCHIVE}")
            add_executable(gta4_host host_pc/main.c)
            target_compile_options(gta4_host PRIVATE ${_GTA4_OPT_FLAGS} ${_GTA4_PGO_COMPILE_FLAGS})
            target_link_options(gta4_host PRIVATE ${_GTA4_HOST_LTO_LINK} "-Wl,--gc-sections" "-rdynamic" "-Wl,-rpath,${_GTA4_RPATH}")
            target_link_libraries(gta4_host PRIVATE
                "-Wl,--start-group"
                "${GTA4_LIFTED_ARCHIVE}"
                gta4_runtime
                "-Wl,--end-group"
            )

            if(_GTA4_VK_ADRENO_HOST_ACTIVE)
                add_executable(gta4_host_y700 host_pc/main.c)
                target_compile_definitions(gta4_host_y700 PRIVATE GTA4_DEFAULT_Y700_SIM=1)
                target_compile_options(gta4_host_y700 PRIVATE ${_GTA4_OPT_FLAGS} ${_GTA4_PGO_COMPILE_FLAGS})
                target_link_options(gta4_host_y700 PRIVATE ${_GTA4_HOST_LTO_LINK} "-Wl,--gc-sections" "-rdynamic" "-Wl,-rpath,${_GTA4_RPATH}")
                target_link_libraries(gta4_host_y700 PRIVATE
                    "-Wl,--start-group"
                    "${GTA4_LIFTED_ARCHIVE}"
                    gta4_runtime
                    "-Wl,--end-group"
                )
            endif()
        endif()
    endif()
endif()
