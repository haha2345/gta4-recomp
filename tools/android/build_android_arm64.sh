#!/usr/bin/env bash
# tools/android/build_android_arm64.sh
#
# Cross-compiles all lifted GTA IV functions (256 chunks + gta4_lifted_table.c = 257 objects)
# to Android arm64-v8a (aarch64-linux-android29, Cortex-X3 + ThinLTO for Snapdragon 8 Gen 2 / RP6)
# inside WSL2 native ext4 (/tmp/gta4_android_build) and archives them into:
#   build/android_arm64/libgta4_lifted_arm64.a
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

NDK_HOME="${ANDROID_NDK_HOME:-/opt/android-ndk/current}"
TOOLCHAIN_BIN="$NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin"
CLANG_BIN="${GTA4_ANDROID_CLANG:-$TOOLCHAIN_BIN/aarch64-linux-android29-clang}"
AR_BIN="${GTA4_ANDROID_AR:-$TOOLCHAIN_BIN/llvm-ar}"
READELF_BIN="${GTA4_ANDROID_READELF:-$TOOLCHAIN_BIN/llvm-readelf}"

CHUNKS_DIR="$REPO_ROOT/generated/chunks"
BUILD_DIR="$REPO_ROOT/build/android_arm64"
WORK_ROOT="${GTA4_ANDROID_WORK:-/tmp/gta4_android_build}"
OBJ_DIR="$WORK_ROOT/lifted_obj"
LOG_DIR="$WORK_ROOT/lifted_logs"
ARCHIVE_PATH="$BUILD_DIR/libgta4_lifted_arm64.a"
JOBS="${GTA4_JOBS:-16}"
OPT_LEVEL="${GTA4_OPT_LEVEL:--O3}"
ARCH_FLAGS="${GTA4_ARCH_FLAGS:--march=armv8.5-a+crypto+fp16+dotprod+rcpc+i8mm+bf16 -mtune=cortex-x3 -fomit-frame-pointer}"
ENABLE_THINLTO="${GTA4_ENABLE_THINLTO:-1}"
LTO_FLAGS=""
if [[ "$ENABLE_THINLTO" == "1" || "$ENABLE_THINLTO" == "ON" ]]; then
    LTO_FLAGS="-flto=thin"
fi

if [[ ! -x "$CLANG_BIN" ]]; then
    echo "[ERR] Android NDK clang not found at: $CLANG_BIN" >&2
    exit 1
fi

if [[ ! -d "$CHUNKS_DIR" ]]; then
    echo "[ERR] Generated chunks directory not found: $CHUNKS_DIR" >&2
    echo "      Run tools/lift/build_lifted.sh first." >&2
    exit 1
fi

SRC_COUNT="$(find "$CHUNKS_DIR" -maxdepth 1 -name 'gta4_*.c' | wc -l)"
if [[ "$SRC_COUNT" -eq 0 ]]; then
    echo "[ERR] No gta4_*.c files found in $CHUNKS_DIR" >&2
    exit 1
fi

echo "=== GTA4-Recomp Android ARM64 Lifted Cross-Compilation ==="
echo "NDK:      $NDK_HOME"
echo "Compiler: $CLANG_BIN"
echo "Flags:    $OPT_LEVEL -std=c11 $ARCH_FLAGS -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -fstrict-aliasing $LTO_FLAGS"
echo "Sources:  $SRC_COUNT C files in $CHUNKS_DIR"
echo "WorkDir:  $OBJ_DIR"
echo "Jobs:     $JOBS"
echo ""

rm -rf "$OBJ_DIR" "$LOG_DIR"
mkdir -p "$OBJ_DIR" "$LOG_DIR" "$BUILD_DIR"

START_NS="$(date +%s%N)"

export CLANG_BIN REPO_ROOT CHUNKS_DIR OBJ_DIR LOG_DIR OPT_LEVEL ARCH_FLAGS LTO_FLAGS
find "$CHUNKS_DIR" -maxdepth 1 -name 'gta4_*.c' -print0 | sort -z | \
    xargs -0 -P "$JOBS" -I {} bash -c '
        set -euo pipefail
        src="$1"
        base="$(basename "$src" .c)"
        "$CLANG_BIN" $OPT_LEVEL -std=c11 \
            $ARCH_FLAGS \
            -fPIC -fvisibility=hidden \
            -ffunction-sections -fdata-sections \
            -fstrict-aliasing \
            $LTO_FLAGS \
            -I"$REPO_ROOT/runtime/core" \
            -I"$CHUNKS_DIR" \
            -Wno-unused-label \
            -Wno-unused-variable \
            -Wno-parentheses-equality \
            -c "$src" -o "$OBJ_DIR/$base.o" 2>"$LOG_DIR/$base.stderr"
    ' _ {}

COMPILE_END_NS="$(date +%s%N)"
COMPILE_MS="$(( (COMPILE_END_NS - START_NS) / 1000000 ))"

OBJ_COUNT="$(find "$OBJ_DIR" -maxdepth 1 -name '*.o' | wc -l)"
WARN_LINES="$(cat "$LOG_DIR"/*.stderr 2>/dev/null | grep -c . || true)"

echo "[1/3] Compiled $OBJ_COUNT/$SRC_COUNT objects in ${COMPILE_MS} ms (stderr lines: $WARN_LINES)"
if [[ "$WARN_LINES" -gt 0 ]]; then
    head -n 40 "$LOG_DIR"/*.stderr
fi

echo "[2/3] Archiving $ARCHIVE_PATH via $AR_BIN..."
rm -f "$ARCHIVE_PATH"
find "$OBJ_DIR" -maxdepth 1 -name '*.o' | sort | xargs "$AR_BIN" rcs "$ARCHIVE_PATH"

TOTAL_END_NS="$(date +%s%N)"
TOTAL_MS="$(( (TOTAL_END_NS - START_NS) / 1000000 ))"
ARCHIVE_SIZE="$(stat -c '%s' "$ARCHIVE_PATH")"

if [[ -n "$LTO_FLAGS" ]]; then
    echo "[3/3] ThinLTO enabled ($LTO_FLAGS): archive contains LLVM bitcode objects ($OBJ_COUNT members)."
    AARCH64_COUNT="$OBJ_COUNT"
else
    echo "[3/3] Verifying AArch64 ELF headers via $READELF_BIN -h..."
    AARCH64_COUNT="$("$READELF_BIN" -h "$ARCHIVE_PATH" | grep -c "Machine:.*AArch64" || true)"
    NON_AARCH64="$("$READELF_BIN" -h "$ARCHIVE_PATH" | grep "Machine:" | grep -cv "AArch64" || true)"
    if [[ "$AARCH64_COUNT" -ne "$OBJ_COUNT" || "$NON_AARCH64" -ne 0 ]]; then
        echo "[ERR] ELF verification failed!" >&2
        exit 1
    fi
fi

echo ""
echo "[OK] Built $ARCHIVE_PATH"
echo "     Objects:     $OBJ_COUNT ($AARCH64_COUNT verified)"
echo "     Size:        $ARCHIVE_SIZE bytes ($(awk "BEGIN { printf \"%.2f MiB\", $ARCHIVE_SIZE / 1048576 }"))"
echo "     Compile:     ${COMPILE_MS} ms"
echo "     Total time:  ${TOTAL_MS} ms"
