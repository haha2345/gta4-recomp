#!/usr/bin/env bash
# tools/android/build_zlib_ng.sh
#
# Builds static zlib-ng (zlib-compat API: libz.a + zlib.h) for BOTH:
#   - x86_64 (SIMD)           -> build/deps_x64/zlib-ng/
#   - arm64-v8a (NEON+CRC32)  -> build/android_arm64/deps/zlib-ng/
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

NDK_HOME="${ANDROID_NDK_HOME:-/opt/android-ndk/current}"
TOOLCHAIN_CMAKE="${NDK_HOME}/build/cmake/android.toolchain.cmake"
TOOLCHAIN_BIN="${NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/bin"
NDK_READELF="${TOOLCHAIN_BIN}/llvm-readelf"
NDK_NM="${TOOLCHAIN_BIN}/llvm-nm"

BUILD_ROOT="${GTA4_BUILD_ROOT:-/tmp/gta4_deps_build}"
SRC_DIR="${BUILD_ROOT}/zlib-ng"
JOBS="${GTA4_JOBS:-16}"

OUT_X64="${REPO_ROOT}/build/deps_x64/zlib-ng"
OUT_ARM64="${REPO_ROOT}/build/android_arm64/deps/zlib-ng"

if [[ ! -f "${SRC_DIR}/CMakeLists.txt" ]]; then
    bash "${SCRIPT_DIR}/setup_third_party.sh"
fi

echo "=== [1/2] Building zlib-ng for Linux x86_64 (SIMD) ==="
WORK_X64="${BUILD_ROOT}/build_zlib_ng_x64"
STAGE_X64="${BUILD_ROOT}/stage_x64/zlib-ng"
rm -rf "${WORK_X64}" "${STAGE_X64}"
mkdir -p "${WORK_X64}" "${STAGE_X64}"

cmake -G Ninja \
    -S "${SRC_DIR}" \
    -B "${WORK_X64}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=clang \
    -DCMAKE_C_FLAGS="-O3 -fPIC" \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="${STAGE_X64}" \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DBUILD_SHARED_LIBS=OFF \
    -DZLIB_COMPAT=ON \
    -DZLIB_ENABLE_TESTS=OFF \
    -DZLIBNG_ENABLE_TESTS=OFF \
    -DWITH_GTEST=OFF \
    -DWITH_OPTIM=ON \
    -DWITH_SSE2=ON \
    -DWITH_SSSE3=ON \
    -DWITH_SSE42=ON \
    -DWITH_PCLMULQDQ=ON \
    -DWITH_AVX2=ON

cmake --build "${WORK_X64}" -j "${JOBS}"
cmake --install "${WORK_X64}"

rm -rf "${OUT_X64}"
mkdir -p "${OUT_X64}"
cp -a "${STAGE_X64}/." "${OUT_X64}/"

echo "=== [2/2] Building zlib-ng for Android arm64-v8a (NEON + ARMv8 CRC32) ==="
WORK_ARM64="${BUILD_ROOT}/build_zlib_ng_arm64"
STAGE_ARM64="${BUILD_ROOT}/stage_arm64/zlib-ng"
rm -rf "${WORK_ARM64}" "${STAGE_ARM64}"
mkdir -p "${WORK_ARM64}" "${STAGE_ARM64}"

cmake -G Ninja \
    -S "${SRC_DIR}" \
    -B "${WORK_ARM64}" \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_CMAKE}" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_FLAGS="-O3 -fPIC -march=armv8.2-a+crypto+fp16+dotprod+rcpc" \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="${STAGE_ARM64}" \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DBUILD_SHARED_LIBS=OFF \
    -DZLIB_COMPAT=ON \
    -DZLIB_ENABLE_TESTS=OFF \
    -DZLIBNG_ENABLE_TESTS=OFF \
    -DWITH_GTEST=OFF \
    -DWITH_OPTIM=ON \
    -DWITH_NEON=ON \
    -DWITH_ACLE=ON

cmake --build "${WORK_ARM64}" -j "${JOBS}"
cmake --install "${WORK_ARM64}"

rm -rf "${OUT_ARM64}"
mkdir -p "${OUT_ARM64}"
cp -a "${STAGE_ARM64}/." "${OUT_ARM64}/"

echo ""
echo "=== Verifying zlib-ng archives ==="
file "${OUT_X64}/lib/libz.a" "${OUT_ARM64}/lib/libz.a"
X64_OK="$(readelf -h "${OUT_X64}/lib/libz.a" | grep -c "Machine:.*Advanced Micro Devices X86-64" || true)"
X64_BAD="$(readelf -h "${OUT_X64}/lib/libz.a" | grep "Machine:" | grep -cv "Advanced Micro Devices X86-64" || true)"
ARM_OK="$("${NDK_READELF}" -h "${OUT_ARM64}/lib/libz.a" | grep -c "Machine:.*AArch64" || true)"
ARM_BAD="$("${NDK_READELF}" -h "${OUT_ARM64}/lib/libz.a" | grep "Machine:" | grep -cv "AArch64" || true)"

if [[ "${X64_OK}" -eq 0 || "${X64_BAD}" -ne 0 ]]; then
    echo "[ERR] x86_64 libz.a ELF verification failed (ok=${X64_OK}, bad=${X64_BAD})" >&2
    exit 1
fi
if [[ "${ARM_OK}" -eq 0 || "${ARM_BAD}" -ne 0 ]]; then
    echo "[ERR] arm64 libz.a ELF verification failed (ok=${ARM_OK}, bad=${ARM_BAD})" >&2
    exit 1
fi

echo "  [OK] x86_64  libz.a: ${X64_OK} ELF64 x86-64 objects"
echo "  [OK] arm64   libz.a: ${ARM_OK} ELF64 AArch64 objects"
echo "  NEON/CRC symbols in arm64 libz.a:"
"${NDK_NM}" --defined-only "${OUT_ARM64}/lib/libz.a" | grep -E "inflate|crc32.*armv8|neon" | head -n 15
ls -lh "${OUT_X64}/lib/libz.a" "${OUT_ARM64}/lib/libz.a"
