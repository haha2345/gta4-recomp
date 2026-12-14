#!/usr/bin/env bash
# tools/android/build_ffmpeg.sh
#
# Cross-compiles minimal LGPL v2.1+ FFmpeg 6.1.2 static PIC libraries
# (libavformat.a, libavcodec.a, libswresample.a, libswscale.a, libavutil.a + headers)
# for BOTH:
#   - x86_64    -> build/deps_x64/ffmpeg/
#   - arm64-v8a -> build/android_arm64/deps/ffmpeg/
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

NDK_HOME="${ANDROID_NDK_HOME:-/opt/android-ndk/current}"
TOOLCHAIN_BIN="${NDK_HOME}/toolchains/llvm/prebuilt/linux-x86_64/bin"
CC_ARM64="${TOOLCHAIN_BIN}/aarch64-linux-android29-clang"
CXX_ARM64="${TOOLCHAIN_BIN}/aarch64-linux-android29-clang++"
AR_ARM64="${TOOLCHAIN_BIN}/llvm-ar"
RANLIB_ARM64="${TOOLCHAIN_BIN}/llvm-ranlib"
STRIP_ARM64="${TOOLCHAIN_BIN}/llvm-strip"
NM_ARM64="${TOOLCHAIN_BIN}/llvm-nm"
READELF_ARM64="${TOOLCHAIN_BIN}/llvm-readelf"

BUILD_ROOT="${GTA4_BUILD_ROOT:-/tmp/gta4_deps_build}"
FFMPEG_SRC="${BUILD_ROOT}/ffmpeg"
JOBS="${GTA4_JOBS:-16}"

OUT_X64="${REPO_ROOT}/build/deps_x64/ffmpeg"
OUT_ARM64="${REPO_ROOT}/build/android_arm64/deps/ffmpeg"

if [[ ! -f "${FFMPEG_SRC}/configure" ]]; then
    bash "${SCRIPT_DIR}/setup_third_party.sh"
fi

COMMON_FLAGS=(
    --enable-static
    --disable-shared
    --enable-pic
    --disable-programs
    --disable-doc
    --disable-avdevice
    --disable-postproc
    --disable-avfilter
    --disable-network
    --disable-autodetect
    --disable-zlib
    --disable-bzlib
    --disable-lzma
    --disable-iconv
    --disable-everything
    --enable-pthreads
    --enable-swscale
    --enable-swresample
    --enable-protocol=file
    --enable-demuxer=bink,asf,wav,mp3,ogg
    --enable-parser=vc1,mpegaudio,aac
    --enable-decoder=bink,binkaudio_dct,binkaudio_rdft,wmav1,wmav2,wmapro,wmv3,vc1,mp3,aac,pcm_s16le
)

echo "=== [1/2] Building FFmpeg 6.1.2 for Linux x86_64 ==="
WORK_X64="${BUILD_ROOT}/build_ffmpeg_x64"
STAGE_X64="${BUILD_ROOT}/stage_x64/ffmpeg"
rm -rf "${WORK_X64}" "${STAGE_X64}"
mkdir -p "${WORK_X64}" "${STAGE_X64}"

X86ASM_OPT=""
if ! command -v nasm >/dev/null 2>&1 && ! command -v yasm >/dev/null 2>&1; then
    X86ASM_OPT="--disable-x86asm"
fi

cd "${WORK_X64}"
"${FFMPEG_SRC}/configure" \
    --prefix="${STAGE_X64}" \
    --arch=x86_64 \
    --target-os=linux \
    --cc=clang \
    --cxx=clang++ \
    --ar=ar \
    --ranlib=ranlib \
    --nm=nm \
    --extra-cflags="-O3 -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections" \
    ${X86ASM_OPT} \
    "${COMMON_FLAGS[@]}"

make -j"${JOBS}"
make install

rm -rf "${OUT_X64}"
mkdir -p "${OUT_X64}"
cp -a "${STAGE_X64}/." "${OUT_X64}/"

echo ""
echo "=== [2/2] Building FFmpeg 6.1.2 for Android arm64-v8a (android-29, NEON) ==="
WORK_ARM64="${BUILD_ROOT}/build_ffmpeg_arm64"
STAGE_ARM64="${BUILD_ROOT}/stage_arm64/ffmpeg"
rm -rf "${WORK_ARM64}" "${STAGE_ARM64}"
mkdir -p "${WORK_ARM64}" "${STAGE_ARM64}"

cd "${WORK_ARM64}"
"${FFMPEG_SRC}/configure" \
    --prefix="${STAGE_ARM64}" \
    --enable-cross-compile \
    --arch=aarch64 \
    --cpu=armv8.2-a \
    --target-os=android \
    --enable-neon \
    --enable-asm \
    --cc="${CC_ARM64}" \
    --cxx="${CXX_ARM64}" \
    --ar="${AR_ARM64}" \
    --ranlib="${RANLIB_ARM64}" \
    --strip="${STRIP_ARM64}" \
    --nm="${NM_ARM64}" \
    --extra-cflags="-O3 -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -march=armv8.2-a+crypto+fp16+dotprod+rcpc" \
    "${COMMON_FLAGS[@]}"

make -j"${JOBS}"
make install

rm -rf "${OUT_ARM64}"
mkdir -p "${OUT_ARM64}"
cp -a "${STAGE_ARM64}/." "${OUT_ARM64}/"

echo ""
echo "=== Verifying FFmpeg static archives (x86_64 + arm64-v8a) ==="
for lib in libavformat.a libavcodec.a libswresample.a libswscale.a libavutil.a; do
    X_LIB="${OUT_X64}/lib/${lib}"
    A_LIB="${OUT_ARM64}/lib/${lib}"
    if [[ ! -f "${X_LIB}" || ! -f "${A_LIB}" ]]; then
        echo "[ERR] Missing FFmpeg library ${lib}" >&2
        exit 1
    fi
    X_OK="$(readelf -h "${X_LIB}" | grep -c "Machine:.*Advanced Micro Devices X86-64" || true)"
    X_BAD="$(readelf -h "${X_LIB}" | grep "Machine:" | grep -cv "Advanced Micro Devices X86-64" || true)"
    A_OK="$("${READELF_ARM64}" -h "${A_LIB}" | grep -c "Machine:.*AArch64" || true)"
    A_BAD="$("${READELF_ARM64}" -h "${A_LIB}" | grep "Machine:" | grep -cv "AArch64" || true)"
    if [[ "${X_OK}" -eq 0 || "${X_BAD}" -ne 0 || "${A_OK}" -eq 0 || "${A_BAD}" -ne 0 ]]; then
        echo "[ERR] ELF check failed for ${lib} (x64=${X_OK}/${X_BAD}, arm64=${A_OK}/${A_BAD})" >&2
        exit 1
    fi
    echo "  [OK] ${lib}: x64=${X_OK} objs, arm64=${A_OK} objs"
done

echo "  Checking ff_bink_decoder symbol:"
nm --defined-only "${OUT_X64}/lib/libavcodec.a" | grep "ff_bink_decoder"
"${NM_ARM64}" --defined-only "${OUT_ARM64}/lib/libavcodec.a" | grep "ff_bink_decoder"
file "${OUT_X64}/lib/"*.a "${OUT_ARM64}/lib/"*.a
ls -lh "${OUT_X64}/lib/"*.a "${OUT_ARM64}/lib/"*.a
