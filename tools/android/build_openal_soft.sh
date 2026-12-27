#!/usr/bin/env bash
# tools/android/build_openal_soft.sh
#
# Builds OpenAL Soft (headers + libopenal.so + libopenal.a) for BOTH:
#   - x86_64 (incl. null/loopback headless backends) -> build/deps_x64/openal-soft/
#   - arm64-v8a (Oboe/AAudio + OpenSLES + NEON + EFX EAX reverb) -> build/android_arm64/deps/openal-soft/
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
# shellcheck source=_env.sh
source "${SCRIPT_DIR}/_env.sh"

TOOLCHAIN_CMAKE="${NDK_HOME}/build/cmake/android.toolchain.cmake"
TOOLCHAIN_BIN="${NDK_TOOLCHAIN_BIN}"
NDK_READELF="${TOOLCHAIN_BIN}/llvm-readelf"
NDK_NM="${TOOLCHAIN_BIN}/llvm-nm"

BUILD_ROOT="${GTA4_BUILD_ROOT:-/tmp/gta4_deps_build}"
SRC_DIR="${BUILD_ROOT}/openal-soft"
OBOE_SRC="${BUILD_ROOT}/oboe"
JOBS="${GTA4_JOBS}"

OUT_X64="${REPO_ROOT}/build/deps_x64/openal-soft"
OUT_ARM64="${REPO_ROOT}/build/android_arm64/deps/openal-soft"

if [[ ! -f "${SRC_DIR}/CMakeLists.txt" || ! -f "${OBOE_SRC}/CMakeLists.txt" ]]; then
    bash "${SCRIPT_DIR}/setup_third_party.sh"
fi

build_openal_x64() {
    local libtype="$1"
    local libtype_lc
    libtype_lc="$(printf '%s' "${libtype}" | tr '[:upper:]' '[:lower:]')"
    local work="${BUILD_ROOT}/build_openal_x64_${libtype_lc}"
    local stage="${BUILD_ROOT}/stage_x64/openal-soft"
    rm -rf "${work}"
    mkdir -p "${work}" "${stage}"

    cmake -G Ninja \
        -S "${SRC_DIR}" \
        -B "${work}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER=clang \
        -DCMAKE_CXX_COMPILER=clang++ \
        -DCMAKE_C_FLAGS="-O3 -fPIC" \
        -DCMAKE_CXX_FLAGS="-O3 -fPIC" \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DCMAKE_INSTALL_PREFIX="${stage}" \
        -DCMAKE_INSTALL_LIBDIR=lib \
        -DLIBTYPE="${libtype}" \
        -DALSOFT_UTILS=OFF \
        -DALSOFT_NO_CONFIG_UTIL=ON \
        -DALSOFT_EXAMPLES=OFF \
        -DALSOFT_TESTS=OFF \
        -DALSOFT_INSTALL_CONFIG=OFF \
        -DALSOFT_INSTALL_HRTF_DATA=OFF \
        -DALSOFT_INSTALL_AMBDEC_PRESETS=OFF \
        -DALSOFT_INSTALL_EXAMPLES=OFF \
        -DALSOFT_INSTALL_UTILS=OFF \
        -DALSOFT_UPDATE_BUILD_VERSION=OFF \
        -DALSOFT_BACKEND_WAVE=ON

    cmake --build "${work}" -j "${JOBS}"
    cmake --install "${work}"
}

build_openal_arm64() {
    local libtype="$1"
    local libtype_lc
    libtype_lc="$(printf '%s' "${libtype}" | tr '[:upper:]' '[:lower:]')"
    local work="${BUILD_ROOT}/build_openal_arm64_${libtype_lc}"
    local stage="${BUILD_ROOT}/stage_arm64/openal-soft"
    rm -rf "${work}"
    mkdir -p "${work}" "${stage}"

    local stl="c++_static"
    local extra_cxx_flags="-O3 -fPIC -march=armv8.2-a+crypto+fp16+dotprod+rcpc"

    local install_opt="ON"
    if [[ "${libtype}" == "STATIC" ]]; then
        install_opt="OFF"
    fi

    cmake -G Ninja \
        -S "${SRC_DIR}" \
        -B "${work}" \
        -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_CMAKE}" \
        -DANDROID_ABI=arm64-v8a \
        -DANDROID_PLATFORM=android-29 \
        -DANDROID_STL="${stl}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_FLAGS="-O3 -fPIC -march=armv8.2-a+crypto+fp16+dotprod+rcpc" \
        -DCMAKE_CXX_FLAGS="${extra_cxx_flags}" \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DCMAKE_INSTALL_PREFIX="${stage}" \
        -DCMAKE_INSTALL_LIBDIR=lib \
        -DLIBTYPE="${libtype}" \
        -DOBOE_SOURCE="${OBOE_SRC}" \
        -DALSOFT_INSTALL="${install_opt}" \
        -DALSOFT_REQUIRE_OBOE=ON \
        -DALSOFT_BACKEND_OBOE=ON \
        -DALSOFT_REQUIRE_OPENSL=ON \
        -DALSOFT_BACKEND_OPENSL=ON \
        -DALSOFT_REQUIRE_NEON=ON \
        -DALSOFT_CPUEXT_NEON=ON \
        -DALSOFT_UTILS=OFF \
        -DALSOFT_NO_CONFIG_UTIL=ON \
        -DALSOFT_EXAMPLES=OFF \
        -DALSOFT_TESTS=OFF \
        -DALSOFT_INSTALL_CONFIG=OFF \
        -DALSOFT_INSTALL_HRTF_DATA=OFF \
        -DALSOFT_INSTALL_AMBDEC_PRESETS=OFF \
        -DALSOFT_INSTALL_EXAMPLES=OFF \
        -DALSOFT_INSTALL_UTILS=OFF \
        -DALSOFT_UPDATE_BUILD_VERSION=OFF \
        -DALSOFT_BACKEND_WAVE=ON

    cmake --build "${work}" -j "${JOBS}"
    if [[ "${install_opt}" == "ON" ]]; then
        cmake --install "${work}"
    else
        mkdir -p "${stage}/lib"
        cp -f "${work}/libopenal.a" "${stage}/lib/libopenal.a"
        if [[ -f "${work}/oboe/liboboe.a" ]]; then
            cp -f "${work}/oboe/liboboe.a" "${stage}/lib/liboboe.a"
        fi
    fi
}

echo "=== [1/2] Building OpenAL Soft for Linux x86_64 (SHARED + STATIC, null/loopback) ==="
rm -rf "${BUILD_ROOT}/stage_x64/openal-soft"
build_openal_x64 STATIC
build_openal_x64 SHARED
rm -rf "${OUT_X64}"
mkdir -p "${OUT_X64}"
cp -a "${BUILD_ROOT}/stage_x64/openal-soft/." "${OUT_X64}/"

echo ""
echo "=== [2/2] Building OpenAL Soft for Android arm64-v8a (Oboe/AAudio + OpenSLES + NEON) ==="
rm -rf "${BUILD_ROOT}/stage_arm64/openal-soft"
build_openal_arm64 STATIC
build_openal_arm64 SHARED
rm -rf "${OUT_ARM64}"
mkdir -p "${OUT_ARM64}"
cp -a "${BUILD_ROOT}/stage_arm64/openal-soft/." "${OUT_ARM64}/"

echo ""
echo "=== Verifying OpenAL Soft outputs ==="
for f in "${OUT_X64}/lib/libopenal.a" "${OUT_X64}/lib/libopenal.so" "${OUT_ARM64}/lib/libopenal.a" "${OUT_ARM64}/lib/libopenal.so"; do
    if [[ ! -f "${f}" ]]; then
        echo "[ERR] Missing OpenAL artifact: ${f}" >&2
        exit 1
    fi
done

X64_SO_REAL="$(gta4_realpath "${OUT_X64}/lib/libopenal.so")"
ARM_SO_REAL="$(gta4_realpath "${OUT_ARM64}/lib/libopenal.so")"
file "${OUT_X64}/lib/libopenal.a" "${X64_SO_REAL}" \
     "${OUT_ARM64}/lib/libopenal.a" "${ARM_SO_REAL}"

ARM_SO_OK="$("${NDK_READELF}" -h "${ARM_SO_REAL}" | grep -c "Machine:.*AArch64" || true)"
if [[ "${ARM_SO_OK}" -ne 1 ]]; then
    echo "[ERR] ARM64 libopenal.so is not AArch64!" >&2
    exit 1
fi

echo "  Checking alcOpenDevice & AL_EFFECT_EAXREVERB:"
nm -D --defined-only "${X64_SO_REAL}" | grep -E " (alcOpenDevice|alEffecti)$"
"${NDK_NM}" -D --defined-only "${ARM_SO_REAL}" | grep -E " (alcOpenDevice|alEffecti)$"
grep -n "AL_EFFECT_EAXREVERB" "${OUT_ARM64}/include/AL/efx.h"
"${NDK_READELF}" -d "${ARM_SO_REAL}" | grep -E "SONAME|NEEDED"
ls -lh "${OUT_X64}/lib/libopenal."* "${OUT_ARM64}/lib/libopenal."*
