cmake_minimum_required(VERSION 3.22.1)
project(gta4recomp_android LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Target guard: Lenovo Legion Y700 Gen5 (Snapdragon 8 Elite / Adreno 840) & arm64-v8a
if(ANDROID AND NOT "${ANDROID_ABI}" STREQUAL "arm64-v8a")
    message(FATAL_ERROR "gta4-recomp Android only supports arm64-v8a (got: ${ANDROID_ABI})")
endif()

# Repository root relative to android/app/src/main/cpp
get_filename_component(GTA4_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.." ABSOLUTE)
include("${GTA4_REPO_ROOT}/cmake/gta4_strong_lifted_syms.cmake")
set(GTA4_RUNTIME_DIR       "${GTA4_REPO_ROOT}/runtime")
set(GTA4_ANDROID_BUILD_DIR "${GTA4_REPO_ROOT}/build/android_arm64")
set(GTA4_DEPS_DIR          "${GTA4_ANDROID_BUILD_DIR}/deps")

set(GTA4_LIFTED_ARCHIVE "${GTA4_ANDROID_BUILD_DIR}/libgta4_lifted_arm64.a"
    CACHE FILEPATH "Prebuilt ARM64 ThinLTO archive of lifted GTAIV.exe functions")
set(GTA4_DXVK_DIR        "${GTA4_DEPS_DIR}/dxvk"
    CACHE PATH "Prebuilt Android ARM64 dxvk-native prefix")
set(GTA4_SDL2_DIR        "${GTA4_DEPS_DIR}/sdl2"
    CACHE PATH "Prebuilt Android ARM64 SDL2 prefix")
set(GTA4_OPENAL_DIR      "${GTA4_DEPS_DIR}/openal-soft"
    CACHE PATH "Prebuilt Android ARM64 OpenAL Soft prefix")
set(GTA4_FFMPEG_DIR      "${GTA4_DEPS_DIR}/ffmpeg"
    CACHE PATH "Prebuilt Android ARM64 FFmpeg prefix")
set(GTA4_ZLIB_NG_DIR     "${GTA4_DEPS_DIR}/zlib-ng"
    CACHE PATH "Prebuilt Android ARM64 zlib-ng prefix")
set(GTA4_DIRECTXMATH_DIR "${GTA4_DEPS_DIR}/DirectXMath"
    CACHE PATH "Prebuilt DirectXMath headers")
set(GTA4_ADRENOTOOLS_DIR "${GTA4_DEPS_DIR}/libadrenotools"
    CACHE PATH "Prebuilt libadrenotools source tree")

option(GTA4_ENABLE_DXVK_NATIVE  "Link Android ARM64 dxvk-native D3D9-over-Vulkan backend" ON)
option(GTA4_ENABLE_VULKAN_BACKEND "Build native Adreno 840 Vulkan 1.3/1.4 D3D9 backend" ON)
option(GTA4_ENABLE_OPENAL       "Link Android ARM64 OpenAL Soft (AAudio/Oboe + EAX)" ON)
option(GTA4_ENABLE_SDL2         "Link Android ARM64 SDL2 (Gamepad/WSI)" ON)
option(GTA4_ENABLE_FFMPEG       "Link Android ARM64 static FFmpeg (Bink + WMVCore)" ON)
option(GTA4_ENABLE_ZLIB_NG      "Link Android ARM64 static zlib-ng (NEON + ARMv8 CRC32)" ON)
option(GTA4_LINK_LIFTED_ARCHIVE "Link prebuilt build/android_arm64/libgta4_lifted_arm64.a" ON)
option(GTA4_LINK_RUNTIME        "Compile and link gta4-recomp runtime C/C++ shims" ON)
option(GTA4_ENABLE_THINLTO      "Enable Clang ThinLTO + lld matching libgta4_lifted_arm64.a" ON)
option(GTA4_ENABLE_ADRENOTOOLS  "Enable optional libadrenotools Turnip loader (OFF for stock libvulkan.so)" OFF)

set(GTA4_ARM64_ISA_FLAGS "-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve -mtune=cortex-x4"
    CACHE STRING "ARM64 ISA/tuning flags verified SIGILL-free on SM8850P Y700 Gen5 (no CSSC/MOPS/SVE)")
separate_arguments(GTA4_ARM64_ISA_FLAGS_LIST NATIVE_COMMAND "${GTA4_ARM64_ISA_FLAGS}")

set(GTA4_CPU_IC_SIZE "16384" CACHE STRING "Per-thread Inline Cache slot count: 8192 (128 KiB) or 16384 (256 KiB)")
set(GTA4_EXP_AOT_MUSTTAIL "0" CACHE STRING "E10 AOT musttail + inline IC fast path (0|1)")
set(GTA4_EXP_AOT_DEVIRT_TOPK "0" CACHE STRING "E10 AOT PGO Top-K monomorphic devirt guard (0|1)")
string(REGEX REPLACE "[uU]$" "" _GTA4_CPU_IC_SIZE_NORM "${GTA4_CPU_IC_SIZE}")
if(NOT "${_GTA4_CPU_IC_SIZE_NORM}" STREQUAL "8192" AND NOT "${_GTA4_CPU_IC_SIZE_NORM}" STREQUAL "16384")
    message(FATAL_ERROR "Invalid GTA4_CPU_IC_SIZE='${GTA4_CPU_IC_SIZE}' (expected 8192 or 16384)")
endif()

set(GTA4_PGO_MODE "" CACHE STRING "PGO mode: empty/off, gen, or use")
set(GTA4_PGO_PROFDATA "" CACHE FILEPATH "Merged .profdata file when GTA4_PGO_MODE=use")
option(GTA4_ENABLE_BOLT "Emit relocations for post-link llvm-bolt in PGO use mode" ON)

string(TOLOWER "${GTA4_PGO_MODE}" _GTA4_PGO_MODE_LOWER)
set(GTA4_PGO_COMPILE_FLAGS "")
set(GTA4_PGO_LINK_FLAGS "")
if(_GTA4_PGO_MODE_LOWER STREQUAL "gen")
    set(GTA4_PGO_COMPILE_FLAGS
        "-DGTA4_PGO_INSTRUMENT=1"
        "-fprofile-generate"
        "-fprofile-update=atomic"
        "SHELL:-mllvm -vp-counters-per-site=6"
    )
    set(GTA4_PGO_LINK_FLAGS
        "-fprofile-generate"
        "-fprofile-update=atomic"
        "-Wl,--undefined=__llvm_profile_set_filename"
        "-Wl,--undefined=__llvm_profile_write_file"
        "-Wl,--undefined=__llvm_profile_reset_counters"
    )
    message(STATUS "  GTA4_PGO_MODE            = gen (atomic instrumentation + 3 profile undefined anchors)")
elseif(_GTA4_PGO_MODE_LOWER STREQUAL "use")
    if(NOT EXISTS "${GTA4_PGO_PROFDATA}")
        message(FATAL_ERROR "GTA4_PGO_MODE=use requires valid GTA4_PGO_PROFDATA (got: '${GTA4_PGO_PROFDATA}')")
    endif()
    set(GTA4_PGO_COMPILE_FLAGS
        "-fprofile-use=${GTA4_PGO_PROFDATA}"
        "-Wno-profile-instr-out-of-date"
        "-Wno-profile-instr-unprofiled"
        "SHELL:-mllvm -enable-ext-tsp-block-placement=1"
        "SHELL:-mllvm -icp-max-prom=4"
    )
    set(GTA4_PGO_LINK_FLAGS
        "-fprofile-use=${GTA4_PGO_PROFDATA}"
        "-Wl,--lto-O3"
        "-Wl,-mllvm,-enable-ext-tsp-block-placement=1"
        "-Wl,-mllvm,-icp-max-prom=4"
        "-Wl,--call-graph-profile-sort=cdsort"
    )
    if("${GTA4_EXP_AOT_MUSTTAIL}" STREQUAL "0" OR "${GTA4_EXP_AOT_MUSTTAIL}" STREQUAL "")
        list(APPEND GTA4_PGO_COMPILE_FLAGS "SHELL:-mllvm -hot-cold-split=true")
        list(APPEND GTA4_PGO_LINK_FLAGS "-Wl,-mllvm,-hot-cold-split=true")
    else()
        # LLVM 19 HotColdSplitting CodeExtractor breaks IR verifier on musttail;
        # BOLT --split-functions --split-all-cold handles hot/cold splitting post-link.
        message(STATUS "  GTA4_EXP_AOT_MUSTTAIL    = ${GTA4_EXP_AOT_MUSTTAIL} (deferring hot-cold-split to BOLT)")
    endif()
    if(GTA4_ENABLE_BOLT)
        list(APPEND GTA4_PGO_LINK_FLAGS "-Wl,--icf=none" "-Wl,--emit-relocs")
        message(STATUS "  GTA4_ENABLE_BOLT         = ON (-Wl,--icf=none -Wl,--emit-relocs)")
    endif()
    message(STATUS "  GTA4_PGO_MODE            = use (${GTA4_PGO_PROFDATA})")
elseif(NOT _GTA4_PGO_MODE_LOWER STREQUAL "" AND NOT _GTA4_PGO_MODE_LOWER STREQUAL "off")
    message(FATAL_ERROR "Invalid GTA4_PGO_MODE='${GTA4_PGO_MODE}' (expected empty/off, gen, or use)")
endif()

set(GTA4_LTO_FLAGS "")
if(GTA4_ENABLE_THINLTO)
    set(GTA4_LTO_FLAGS "-flto=thin")
endif()

message(STATUS "=== gta4-recomp Android ARM64 Backend Configuration ===")
message(STATUS "  GTA4_LINK_RUNTIME        = ${GTA4_LINK_RUNTIME}")
message(STATUS "  GTA4_LINK_LIFTED_ARCHIVE = ${GTA4_LINK_LIFTED_ARCHIVE}")
message(STATUS "  GTA4_ENABLE_DXVK_NATIVE  = ${GTA4_ENABLE_DXVK_NATIVE} (${GTA4_DXVK_DIR})")
message(STATUS "  GTA4_ENABLE_OPENAL       = ${GTA4_ENABLE_OPENAL} (${GTA4_OPENAL_DIR})")
message(STATUS "  GTA4_ENABLE_SDL2         = ${GTA4_ENABLE_SDL2} (${GTA4_SDL2_DIR})")
message(STATUS "  GTA4_ENABLE_FFMPEG       = ${GTA4_ENABLE_FFMPEG} (${GTA4_FFMPEG_DIR})")
message(STATUS "  GTA4_ENABLE_ZLIB_NG      = ${GTA4_ENABLE_ZLIB_NG} (${GTA4_ZLIB_NG_DIR})")
message(STATUS "  GTA4_ENABLE_THINLTO      = ${GTA4_ENABLE_THINLTO}")
message(STATUS "  GTA4_CPU_IC_SIZE         = ${_GTA4_CPU_IC_SIZE_NORM}")

# ---------------------------------------------------------------------------
# 1. Prebuilt Android ARM64 Backends
# ---------------------------------------------------------------------------
set(GTA4_BUNDLED_SHARED_LIBS "")

if(GTA4_ENABLE_SDL2)
    if(NOT EXISTS "${GTA4_SDL2_DIR}/lib/libSDL2.so")
        message(FATAL_ERROR "ARM64 libSDL2.so not found in ${GTA4_SDL2_DIR}/lib")
    endif()
    add_library(gta4_sdl2_arm64 SHARED IMPORTED GLOBAL)
    set_target_properties(gta4_sdl2_arm64 PROPERTIES
        IMPORTED_LOCATION "${GTA4_SDL2_DIR}/lib/libSDL2.so"
        IMPORTED_NO_SONAME FALSE
        INTERFACE_INCLUDE_DIRECTORIES "${GTA4_SDL2_DIR}/include;${GTA4_SDL2_DIR}/include/SDL2"
    )
    list(APPEND GTA4_BUNDLED_SHARED_LIBS "${GTA4_SDL2_DIR}/lib/libSDL2.so")
endif()

if(GTA4_ENABLE_DXVK_NATIVE)
    if(NOT EXISTS "${GTA4_DXVK_DIR}/lib/libdxvk_d3d9.so")
        message(FATAL_ERROR "ARM64 libdxvk_d3d9.so not found in ${GTA4_DXVK_DIR}/lib")
    endif()
    add_library(gta4_dxvk_d3d9_arm64 SHARED IMPORTED GLOBAL)
    set_target_properties(gta4_dxvk_d3d9_arm64 PROPERTIES
        IMPORTED_LOCATION "${GTA4_DXVK_DIR}/lib/libdxvk_d3d9.so"
        IMPORTED_NO_SONAME FALSE
        INTERFACE_INCLUDE_DIRECTORIES "${GTA4_DXVK_DIR}/include/dxvk"
    )
    list(APPEND GTA4_BUNDLED_SHARED_LIBS "${GTA4_DXVK_DIR}/lib/libdxvk_d3d9.so")
endif()

if(GTA4_ENABLE_OPENAL)
    if(NOT EXISTS "${GTA4_OPENAL_DIR}/lib/libopenal.so")
        message(FATAL_ERROR "ARM64 libopenal.so not found in ${GTA4_OPENAL_DIR}/lib")
    endif()
    add_library(gta4_openal_arm64 SHARED IMPORTED GLOBAL)
    set_target_properties(gta4_openal_arm64 PROPERTIES
        IMPORTED_LOCATION "${GTA4_OPENAL_DIR}/lib/libopenal.so"
        IMPORTED_NO_SONAME FALSE
        INTERFACE_INCLUDE_DIRECTORIES "${GTA4_OPENAL_DIR}/include"
    )
    list(APPEND GTA4_BUNDLED_SHARED_LIBS "${GTA4_OPENAL_DIR}/lib/libopenal.so")
endif()

set(GTA4_FFMPEG_LIBS "")
if(GTA4_ENABLE_FFMPEG)
    if(NOT EXISTS "${GTA4_FFMPEG_DIR}/lib/libavcodec.a")
        message(FATAL_ERROR "ARM64 FFmpeg not found in ${GTA4_FFMPEG_DIR}/lib")
    endif()
    set(GTA4_FFMPEG_LIBS
        "${GTA4_FFMPEG_DIR}/lib/libavformat.a"
        "${GTA4_FFMPEG_DIR}/lib/libavcodec.a"
        "${GTA4_FFMPEG_DIR}/lib/libswresample.a"
        "${GTA4_FFMPEG_DIR}/lib/libswscale.a"
        "${GTA4_FFMPEG_DIR}/lib/libavutil.a"
    )
endif()

set(GTA4_ZLIB_NG_LIB "")
if(GTA4_ENABLE_ZLIB_NG)
    if(NOT EXISTS "${GTA4_ZLIB_NG_DIR}/lib/libz.a")
        message(FATAL_ERROR "ARM64 zlib-ng libz.a not found in ${GTA4_ZLIB_NG_DIR}/lib")
    endif()
    set(GTA4_ZLIB_NG_LIB "${GTA4_ZLIB_NG_DIR}/lib/libz.a")
endif()

# ---------------------------------------------------------------------------
# 2. Optional libadrenotools (disabled by default; Y700 Gen5 binds stock libvulkan.so)
# ---------------------------------------------------------------------------
if(ANDROID AND GTA4_ENABLE_ADRENOTOOLS AND EXISTS "${GTA4_ADRENOTOOLS_DIR}/CMakeLists.txt")
    if(NOT DEFINED CMAKE_ANDROID_ARCH_ABI)
        set(CMAKE_ANDROID_ARCH_ABI "${ANDROID_ABI}")
    endif()
    add_subdirectory("${GTA4_ADRENOTOOLS_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/libadrenotools")
    set(GTA4_HAS_ADRENOTOOLS ON)
else()
    message(STATUS "Building for stock Android libvulkan.so (GTA4_ENABLE_ADRENOTOOLS=${GTA4_ENABLE_ADRENOTOOLS})")
    set(GTA4_HAS_ADRENOTOOLS OFF)
endif()

# ---------------------------------------------------------------------------
# 3. gta4-recomp runtime library (all runtime/* modules)
# ---------------------------------------------------------------------------
if(GTA4_LINK_RUNTIME)
    set(GTA4_RUNTIME_SOURCES
        "${GTA4_RUNTIME_DIR}/core/mem.c"
        "${GTA4_RUNTIME_DIR}/core/dispatch.c"
        "${GTA4_RUNTIME_DIR}/core/flight_recorder.c"
        "${GTA4_RUNTIME_DIR}/core/pe_loader.c"
        "${GTA4_RUNTIME_DIR}/core/tls_seh.c"
        "${GTA4_RUNTIME_DIR}/core/runtime_glue.c"
        "${GTA4_RUNTIME_DIR}/vcomp/sched_rp6.c"
        "${GTA4_RUNTIME_DIR}/native_overrides/zlib_ng_bridge.c"
        "${GTA4_RUNTIME_DIR}/native_overrides/crt_overrides.c"
        "${GTA4_RUNTIME_DIR}/native_overrides/rage_hash_math.cpp"
        "${GTA4_RUNTIME_DIR}/native_overrides/rage_font.cpp"
        "${GTA4_RUNTIME_DIR}/native_overrides/rage_hotspots_neon.cpp"
        "${GTA4_RUNTIME_DIR}/native_overrides/rage_vis_neon.cpp"
        "${GTA4_RUNTIME_DIR}/native_overrides/rage_phys_aud_neon.cpp"
        "${GTA4_RUNTIME_DIR}/rage_fixes/rage_fixes.cpp"
        "${GTA4_RUNTIME_DIR}/rage_fixes/vfs_hud_scaler.cpp"
        "${GTA4_RUNTIME_DIR}/d3d9_bridge/d3d9_shim.c"
        "${GTA4_RUNTIME_DIR}/d3d9_bridge/d3d9_ctab.c"
        "${GTA4_RUNTIME_DIR}/d3d9_bridge/d3dx9_math.cpp"
        "${GTA4_RUNTIME_DIR}/d3d9_bridge/d3dx9_c_bridge.cpp"
        "${GTA4_RUNTIME_DIR}/d3d9_bridge/rp6_glyphs.c"
        "${GTA4_RUNTIME_DIR}/d3d9_bridge/sm3_ir.cpp"
        "${GTA4_RUNTIME_DIR}/d3d9_bridge/vulkan_shader_spv.cpp"
        "${GTA4_RUNTIME_DIR}/win32/kernel32_shim.c"
        "${GTA4_RUNTIME_DIR}/win32/user32_gdi32_shim.c"
        "${GTA4_RUNTIME_DIR}/win32/misc_win32_shim.c"
        "${GTA4_RUNTIME_DIR}/win32/crypt_wintrust_ws2_shim.c"
        "${GTA4_RUNTIME_DIR}/win32/offline_trilogy_shim.c"
        "${GTA4_RUNTIME_DIR}/audio/dsound_openal_shim.c"
        "${GTA4_RUNTIME_DIR}/audio/winmm_audio_shim.c"
        "${GTA4_RUNTIME_DIR}/audio/wmvcore_ffmpeg_shim.c"
        "${GTA4_RUNTIME_DIR}/video/binkw32_ffmpeg_shim.c"
        "${GTA4_RUNTIME_DIR}/input/sdl_rp6_input.c"
        "${GTA4_RUNTIME_DIR}/input/dinput8_xinput_shim.c"
    )

    if(GTA4_ENABLE_DXVK_NATIVE)
        list(APPEND GTA4_RUNTIME_SOURCES "${GTA4_RUNTIME_DIR}/d3d9_bridge/dxvk_backend.cpp")
    endif()
    if(GTA4_ENABLE_VULKAN_BACKEND)
        list(APPEND GTA4_RUNTIME_SOURCES
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/vulkan_adreno_core.cpp"
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/vulkan_adreno_ops.cpp"
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/upscalers/e04_compute_upscalers.cpp"
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/upscalers/e05_fsr4_npu_bridge.cpp"
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/upscalers/fsr4npu/fsr4_qnn.c"
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/upscalers/fsr4npu/fsr412_lite.c"
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/upscalers/fsr4npu/fsr411_full_gpu.c"
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/fg/e06_fg_engine.cpp"
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/fg/qcom_spacewarp/e07_spacewarp.cpp"
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/fg/wfg/src/vk_dispatch.c"
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/fg/wfg/src/vkr_dis.c"
        )
        set_source_files_properties(
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/fg/wfg/src/vk_dispatch.c"
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/fg/wfg/src/vkr_dis.c"
            PROPERTIES
                INCLUDE_DIRECTORIES "${GTA4_RUNTIME_DIR}/d3d9_bridge/fg/wfg;${GTA4_RUNTIME_DIR}/d3d9_bridge/fg/wfg/include;${GTA4_RUNTIME_DIR}/d3d9_bridge/fg/wfg/src"
                COMPILE_DEFINITIONS "VK_USE_PLATFORM_ANDROID_KHR"
        )
        set_source_files_properties(
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/upscalers/fsr4npu/fsr4_qnn.c"
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/upscalers/fsr4npu/fsr412_lite.c"
            "${GTA4_RUNTIME_DIR}/d3d9_bridge/upscalers/fsr4npu/fsr411_full_gpu.c"
            PROPERTIES COMPILE_DEFINITIONS "WL_FSR4_DIAG=1"
        )
    endif()
    if(EXISTS "${GTA4_RUNTIME_DIR}/qa/qa_autopilot.c")
        list(APPEND GTA4_RUNTIME_SOURCES "${GTA4_RUNTIME_DIR}/qa/qa_autopilot.c")
    endif()

    add_library(gta4_runtime STATIC ${GTA4_RUNTIME_SOURCES})
    target_compile_definitions(gta4_runtime PUBLIC
        "GTA4_CPU_IC_SIZE=${_GTA4_CPU_IC_SIZE_NORM}u"
        "GTA4_EXP_AOT_MUSTTAIL=${GTA4_EXP_AOT_MUSTTAIL}"
        "GTA4_EXP_AOT_DEVIRT_TOPK=${GTA4_EXP_AOT_DEVIRT_TOPK}"
    )
    if(EXISTS "${GTA4_RUNTIME_DIR}/qa/qa_autopilot.c")
        target_include_directories(gta4_runtime PUBLIC "${GTA4_RUNTIME_DIR}/qa")
    endif()

    if(GTA4_ENABLE_ZLIB_NG)
        target_include_directories(gta4_runtime BEFORE PUBLIC "${GTA4_ZLIB_NG_DIR}/include")
        target_link_libraries(gta4_runtime PUBLIC "${GTA4_ZLIB_NG_LIB}")
    endif()

    target_include_directories(gta4_runtime PUBLIC
        "${GTA4_RUNTIME_DIR}/core"
        "${GTA4_RUNTIME_DIR}/vcomp"
        "${GTA4_RUNTIME_DIR}/native_overrides"
        "${GTA4_RUNTIME_DIR}/rage_fixes"
        "${GTA4_RUNTIME_DIR}/d3d9_bridge"
        "${GTA4_RUNTIME_DIR}/d3d9_bridge/sal_compat"
        "${GTA4_DIRECTXMATH_DIR}/Inc"
        "${GTA4_RUNTIME_DIR}/win32"
        "${GTA4_RUNTIME_DIR}/audio"
        "${GTA4_RUNTIME_DIR}/video"
        "${GTA4_RUNTIME_DIR}/input"
    )

    target_compile_options(gta4_runtime PRIVATE
        -O3
        -fomit-frame-pointer
        -fno-math-errno
        -fno-trapping-math
        $<$<COMPILE_LANGUAGE:C>:-fstrict-aliasing>
        $<$<COMPILE_LANGUAGE:CXX>:-fno-strict-aliasing>
        -fPIC
        -fvisibility=hidden
        -ffunction-sections
        -fdata-sections
        -ffixed-x28
        ${GTA4_ARM64_ISA_FLAGS_LIST}
        ${GTA4_LTO_FLAGS}
        ${GTA4_PGO_COMPILE_FLAGS}
        -Wno-unused-parameter
        -Wno-unused-function
    )
    target_link_libraries(gta4_runtime PUBLIC log m z aaudio)

    if(GTA4_ENABLE_SDL2)
        target_compile_definitions(gta4_runtime PUBLIC GTA4_ENABLE_SDL2=1 DW8_ENABLE_SDL2=1)
        target_link_libraries(gta4_runtime PUBLIC gta4_sdl2_arm64)
    endif()
    if(GTA4_ENABLE_OPENAL)
        target_compile_definitions(gta4_runtime PUBLIC GTA4_ENABLE_OPENAL=1)
        target_link_libraries(gta4_runtime PUBLIC gta4_openal_arm64)
    endif()
    if(GTA4_ENABLE_DXVK_NATIVE)
        target_compile_definitions(gta4_runtime PUBLIC GTA4_ENABLE_DXVK_NATIVE=1 DW8_ENABLE_DXVK_NATIVE=1)
        target_include_directories(gta4_runtime PUBLIC "${GTA4_DXVK_DIR}/include/dxvk")
    endif()
    if(GTA4_ENABLE_VULKAN_BACKEND)
        target_compile_definitions(gta4_runtime PUBLIC GTA4_ENABLE_VULKAN_BACKEND=1)
        target_link_libraries(gta4_runtime PUBLIC vulkan android)
    endif()
    if(GTA4_ENABLE_FFMPEG)
        target_compile_definitions(gta4_runtime PUBLIC GTA4_ENABLE_FFMPEG=1)
        target_include_directories(gta4_runtime PUBLIC "${GTA4_FFMPEG_DIR}/include")
        target_link_libraries(gta4_runtime PUBLIC ${GTA4_FFMPEG_LIBS})
    endif()
endif()

# ---------------------------------------------------------------------------
# 4. Main JNI shared library: libgta4recomp.so
# ---------------------------------------------------------------------------
add_library(gta4recomp SHARED
    adreno_driver.h
    adreno_driver.cpp
    power_telemetry_classifier.h
    power_telemetry_classifier.cpp
    jni_bridge.cpp
)

if(GTA4_ENABLE_ZLIB_NG)
    target_include_directories(gta4recomp BEFORE PRIVATE "${GTA4_ZLIB_NG_DIR}/include")
endif()

target_compile_definitions(gta4recomp PRIVATE
    "GTA4_CPU_IC_SIZE=${_GTA4_CPU_IC_SIZE_NORM}u"
    "GTA4_EXP_AOT_MUSTTAIL=${GTA4_EXP_AOT_MUSTTAIL}"
    "GTA4_EXP_AOT_DEVIRT_TOPK=${GTA4_EXP_AOT_DEVIRT_TOPK}"
)

target_compile_options(gta4recomp PRIVATE
    -O3
    -fomit-frame-pointer
    -fno-math-errno
    -fno-trapping-math
    -fstrict-aliasing
    -fPIC
    -fvisibility=hidden
    -ffunction-sections
    -fdata-sections
    -ffixed-x28
    ${GTA4_ARM64_ISA_FLAGS_LIST}
    ${GTA4_LTO_FLAGS}
    ${GTA4_PGO_COMPILE_FLAGS}
    -Wall
    -Wextra
    -Wno-unused-parameter
)

# Link with lld + ThinLTO and export Android Turnip/ANativeWindow symbols in .dynsym
# for dynamic resolution by libdxvk_d3d9.so via dlsym(RTLD_DEFAULT / RTLD_NOLOAD).
target_link_options(gta4recomp PRIVATE
    "-fuse-ld=lld"
    ${GTA4_LTO_FLAGS}
    "-Wl,-O2"
    "-Wl,--build-id=sha1"
    "-Wl,-z,max-page-size=0x4000"
    "-Wl,-z,now"
    "-Wl,--icf=safe"
    "-Wl,--gc-sections"
    ${GTA4_PGO_LINK_FLAGS}
    "-Wl,--undefined=gta4_wire_subsystem_hooks"
    "-Wl,--undefined=gta4_fr_init"
    "-Wl,--export-dynamic-symbol=gta4_android_get_vk_instance_proc_addr"
    "-Wl,--export-dynamic-symbol=gta4_android_get_vulkan_handle"
    "-Wl,--export-dynamic-symbol=gta4_android_is_using_turnip"
    "-Wl,--export-dynamic-symbol=gta4_android_get_native_window"
    "-Wl,--export-dynamic-symbol=gta4_android_get_window_size"
    "-Wl,--export-dynamic-symbol=gta4_android_get_target_refresh_hz"
    "-Wl,--export-dynamic-symbol=gta4_android_get_surface_generation"
    "-Wl,--export-dynamic-symbol=gta4_android_wait_for_surface"
    "-Wl,--export-dynamic-symbol=gta4_android_begin_present"
    "-Wl,--export-dynamic-symbol=gta4_android_end_present"
    "-Wl,--export-dynamic-symbol=gta4_android_is_game_running"
)

if(GTA4_LINK_RUNTIME AND EXISTS "${GTA4_RUNTIME_DIR}/qa/qa_autopilot.c")
    target_link_options(gta4recomp PRIVATE
        "-Wl,--undefined=gta4_qa_autopilot_init"
        "-Wl,--undefined=gta4_qa_autopilot_on_present"
        "-Wl,--undefined=gta4_qa_autopilot_flush_env"
    )
endif()

if(GTA4_HAS_ADRENOTOOLS)
    target_compile_definitions(gta4recomp PRIVATE GTA4_HAVE_ADRENOTOOLS=1)
    target_link_libraries(gta4recomp PRIVATE adrenotools)
    add_dependencies(gta4recomp main_hook hook_impl file_redirect_hook gsl_alloc_hook)
endif()

if(GTA4_LINK_LIFTED_ARCHIVE AND EXISTS "${GTA4_LIFTED_ARCHIVE}")
    message(STATUS "Linking prebuilt lifted ARM64 archive: ${GTA4_LIFTED_ARCHIVE}")
    add_library(gta4_lifted_arm64 STATIC IMPORTED GLOBAL)
    set_target_properties(gta4_lifted_arm64 PROPERTIES
        IMPORTED_LOCATION "${GTA4_LIFTED_ARCHIVE}"
    )
    gta4_target_link_strong_lifted_syms(gta4recomp)
    if(GTA4_LINK_RUNTIME)
        target_compile_definitions(gta4recomp PRIVATE GTA4_LINK_RUNTIME=1)
        target_link_libraries(gta4recomp PRIVATE
            "-Wl,--start-group"
            gta4_lifted_arm64
            gta4_runtime
            "-Wl,--end-group"
        )
    else()
        target_link_libraries(gta4recomp PRIVATE gta4_lifted_arm64)
    endif()
else()
    message(WARNING "Lifted ARM64 archive not found at ${GTA4_LIFTED_ARCHIVE}; "
                    "run tools/android/build_android_arm64.sh to generate it.")
    if(GTA4_LINK_RUNTIME)
        target_compile_definitions(gta4recomp PRIVATE GTA4_LINK_RUNTIME=1)
        target_link_libraries(gta4recomp PRIVATE gta4_runtime)
    endif()
endif()

if(GTA4_ENABLE_DXVK_NATIVE)
    target_compile_definitions(gta4recomp PRIVATE GTA4_ENABLE_DXVK_NATIVE=1)
    target_include_directories(gta4recomp PRIVATE "${GTA4_DXVK_DIR}/include/dxvk")
endif()
if(GTA4_ENABLE_OPENAL)
    target_compile_definitions(gta4recomp PRIVATE GTA4_ENABLE_OPENAL=1)
    target_link_libraries(gta4recomp PRIVATE gta4_openal_arm64)
endif()
if(GTA4_ENABLE_SDL2)
    target_compile_definitions(gta4recomp PRIVATE GTA4_ENABLE_SDL2=1)
    target_link_libraries(gta4recomp PRIVATE gta4_sdl2_arm64)
endif()
if(GTA4_ENABLE_FFMPEG)
    target_compile_definitions(gta4recomp PRIVATE GTA4_ENABLE_FFMPEG=1)
    target_include_directories(gta4recomp PRIVATE "${GTA4_FFMPEG_DIR}/include")
    target_link_libraries(gta4recomp PRIVATE ${GTA4_FFMPEG_LIBS})
endif()
if(GTA4_ENABLE_ZLIB_NG)
    target_link_libraries(gta4recomp PRIVATE "${GTA4_ZLIB_NG_LIB}")
endif()

target_link_libraries(gta4recomp PRIVATE
    vulkan
    aaudio
    android
    log
    z
    dl
    m
)

# Stage prebuilt shared backends (libSDL2.so, libdxvk_d3d9.so, libopenal.so) alongside libgta4recomp.so
foreach(_shared_lib IN LISTS GTA4_BUNDLED_SHARED_LIBS)
    add_custom_command(TARGET gta4recomp POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${_shared_lib}"
            "$<TARGET_FILE_DIR:gta4recomp>/"
        COMMENT "Staging ${_shared_lib} into $<TARGET_FILE_DIR:gta4recomp>"
    )
endforeach()
