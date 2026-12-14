#!/usr/bin/env bash
# tools/android/run_arm64_qemu_test.sh
#
# Dual-architecture ARM64 (NDK r27c + /usr/bin/qemu-aarch64) runtime audit,
# Bionic symbol collision check, 84-check smoke_test, lifter_diff_test, and
# gta4_host_arm64 PE boot verification.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
GAME_DIR="${1:-/mnt/d/BaiduNetdiskDownload/Grand Theft Auto IV-TCE}"

NDK_ROOT="${ANDROID_NDK_HOME:-/opt/android-ndk/current}"
NDK_BIN="${NDK_ROOT}/toolchains/llvm/prebuilt/linux-x86_64/bin"
CC="${NDK_BIN}/aarch64-linux-android29-clang"
CXX="${NDK_BIN}/aarch64-linux-android29-clang++"
AR="${NDK_BIN}/llvm-ar"
NM="${NDK_BIN}/llvm-nm"
READELF="${NDK_BIN}/llvm-readelf"
QEMU_AARCH64="${QEMU_AARCH64:-/usr/bin/qemu-aarch64}"

DEPS_ARM64="${REPO_ROOT}/build/android_arm64/deps"
LIFTED_ARM64="${REPO_ROOT}/build/android_arm64/libgta4_lifted_arm64.a"
BUILD_DIR="${GTA4_QEMU_BUILD_DIR:-/tmp/gta4_qemu_build}"

for tool in "$CC" "$CXX" "$AR" "$NM" "$READELF" "$QEMU_AARCH64"; do
    if [[ ! -x "$tool" ]]; then
        echo "[arm64-qa] ERROR: Missing executable tool: $tool" >&2
        exit 1
    fi
done

if [[ ! -f "$LIFTED_ARM64" ]]; then
    echo "[arm64-qa] ERROR: Missing ARM64 lifted archive: $LIFTED_ARM64" >&2
    exit 1
fi

rm -rf "$BUILD_DIR"
mkdir -p "$BUILD_DIR/obj"

echo "=== [1/6] Auditing build/android_arm64/libgta4_lifted_arm64.a ==="
LIFTED_OBJS="$("$AR" t "$LIFTED_ARM64" | wc -l)"
echo "[arm64-qa] libgta4_lifted_arm64.a object count: $LIFTED_OBJS"
if [[ "$LIFTED_OBJS" -lt 257 ]]; then
    echo "[arm64-qa] ERROR: Expected >= 257 lifted objects, got $LIFTED_OBJS" >&2
    exit 1
fi

COMMON_INCS=(
    "-I${REPO_ROOT}/runtime/core"
    "-I${REPO_ROOT}/runtime/vcomp"
    "-I${REPO_ROOT}/runtime/native_overrides"
    "-I${REPO_ROOT}/runtime/rage_fixes"
    "-I${REPO_ROOT}/runtime/d3d9_bridge"
    "-I${REPO_ROOT}/runtime/d3d9_bridge/sal_compat"
    "-I${REPO_ROOT}/runtime/win32"
    "-I${REPO_ROOT}/runtime/audio"
    "-I${REPO_ROOT}/runtime/video"
    "-I${REPO_ROOT}/runtime/input"
    "-I${DEPS_ARM64}/dxvk/include/native/directx"
    "-I${DEPS_ARM64}/dxvk/include/native/windows"
    "-I${DEPS_ARM64}/DirectXMath/Inc"
    "-I${DEPS_ARM64}/ffmpeg/include"
    "-I${DEPS_ARM64}/openal-soft/include"
    "-I${DEPS_ARM64}/openal-soft/include/AL"
    "-I${DEPS_ARM64}/zlib-ng/include"
    "-I${DEPS_ARM64}/sdl2/include/SDL2"
)

C_FLAGS=(
    -O2 -g0 -fPIC -Wno-macro-redefined
    -march=armv8.2-a -mcpu=cortex-x3
    -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L
    -DGTA4_ENABLE_D3D9_STUB=1
    "${COMMON_INCS[@]}"
)
CXX_FLAGS=(
    -O2 -g0 -fPIC -std=c++17 -Wno-macro-redefined
    -march=armv8.2-a -mcpu=cortex-x3
    -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L
    -DGTA4_ENABLE_D3D9_STUB=1
    "${COMMON_INCS[@]}"
)

RUNTIME_C_SRCS=(
    runtime/core/mem.c
    runtime/core/tls_seh.c
    runtime/core/pe_loader.c
    runtime/core/dispatch.c
    runtime/core/runtime_glue.c
    runtime/vcomp/sched_rp6.c
    runtime/native_overrides/zlib_ng_bridge.c
    runtime/native_overrides/crt_overrides.c
    runtime/d3d9_bridge/d3d9_shim.c
    runtime/d3d9_bridge/d3d9_ctab.c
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

RUNTIME_CXX_SRCS=(
    runtime/native_overrides/rage_hash_math.cpp
    runtime/native_overrides/rage_font.cpp
    runtime/rage_fixes/rage_fixes.cpp
    runtime/rage_fixes/vfs_hud_scaler.cpp
    runtime/d3d9_bridge/d3dx9_math.cpp
    runtime/d3d9_bridge/d3dx9_c_bridge.cpp
)

echo "=== [2/6] Cross-compiling gta4_runtime for AArch64 (NDK r27c, cortex-x3) ==="
OBJS=()
for src in "${RUNTIME_C_SRCS[@]}"; do
    obj="${BUILD_DIR}/obj/$(basename "${src}").o"
    "$CC" "${C_FLAGS[@]}" -c "${REPO_ROOT}/${src}" -o "$obj"
    OBJS+=("$obj")
done
for src in "${RUNTIME_CXX_SRCS[@]}"; do
    obj="${BUILD_DIR}/obj/$(basename "${src}").o"
    "$CXX" "${CXX_FLAGS[@]}" -c "${REPO_ROOT}/${src}" -o "$obj"
    OBJS+=("$obj")
done

"$AR" rcs "${BUILD_DIR}/libgta4_runtime_arm64.a" "${OBJS[@]}"
echo "[arm64-qa] Built ${BUILD_DIR}/libgta4_runtime_arm64.a (${#OBJS[@]} objects)"

# Static NDK stubs for libopenal.a / liboboe.a under standalone -static QEMU
cat << 'EOF' > "${BUILD_DIR}/qemu_ndk_stubs.c"
#include <stdarg.h>
#include <stddef.h>
int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
    (void)prio; (void)tag; (void)fmt; return 0;
}
int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap) {
    (void)prio; (void)tag; (void)fmt; (void)ap; return 0;
}
int __android_log_write(int prio, const char *tag, const char *text) {
    (void)prio; (void)tag; (void)text; return 0;
}
void *dlopen(const char *filename, int flag) { (void)filename; (void)flag; return NULL; }
void *dlsym(void *handle, const char *symbol) { (void)handle; (void)symbol; return NULL; }
int dlclose(void *handle) { (void)handle; return 0; }
const char *dlerror(void) { return "static qemu build"; }
EOF
"$CC" -O2 -fPIC -march=armv8.2-a -mcpu=cortex-x3 -c "${BUILD_DIR}/qemu_ndk_stubs.c" -o "${BUILD_DIR}/qemu_ndk_stubs.o"

echo "=== [3/6] Checking shared library for Bionic symbol collisions ==="
PROBE_SO="${BUILD_DIR}/libgta4_runtime_probe.so"
"$CXX" -shared -fPIC -march=armv8.2-a -mcpu=cortex-x3 \
    -Wl,-u,gta4_wire_subsystem_hooks \
    -Wl,--whole-archive "${BUILD_DIR}/libgta4_runtime_arm64.a" -Wl,--no-whole-archive \
    "${DEPS_ARM64}/ffmpeg/lib/libavformat.a" \
    "${DEPS_ARM64}/ffmpeg/lib/libavcodec.a" \
    "${DEPS_ARM64}/ffmpeg/lib/libswresample.a" \
    "${DEPS_ARM64}/ffmpeg/lib/libswscale.a" \
    "${DEPS_ARM64}/ffmpeg/lib/libavutil.a" \
    "${DEPS_ARM64}/openal-soft/lib/libopenal.a" \
    "${DEPS_ARM64}/openal-soft/lib/liboboe.a" \
    "${DEPS_ARM64}/zlib-ng/lib/libz.a" \
    -llog -ldl -lm -pthread \
    -o "$PROBE_SO"

PROBE_MACHINE="$("$READELF" -h "$PROBE_SO" | awk -F: '/Machine:/ {gsub(/^[ \t]+/, "", $2); print $2}')"
echo "[arm64-qa] Probe ELF Machine: $PROBE_MACHINE"
if [[ "$PROBE_MACHINE" != *"AArch64"* ]]; then
    echo "[arm64-qa] ERROR: Unexpected ELF machine: $PROBE_MACHINE" >&2
    exit 1
fi

BIONIC_COLLISIONS="$("$NM" -D --defined-only "$PROBE_SO" | awk '{print $3}' | grep -E '^(malloc|free|calloc|realloc|memalign|posix_memalign|memcpy|memmove|memset|memcmp|strlen|strcmp|strncmp|strcpy|strncpy|qsort|bsearch|fopen|fclose|fread|fwrite|fseek|ftell|open|read|write|close|lseek|stat|fstat|mmap|munmap|mprotect|madvise|dlopen|dlsym|dlclose|dlerror|pthread_create|pthread_join|pthread_mutex_lock|pthread_mutex_unlock)$' || true)"
COLLISION_COUNT=0
if [[ -n "$BIONIC_COLLISIONS" ]]; then
    COLLISION_COUNT="$(printf '%s\n' "$BIONIC_COLLISIONS" | wc -l)"
fi
echo "[arm64-qa] Bionic/zlib exported symbol collisions: $COLLISION_COUNT"
if [[ "$COLLISION_COUNT" -ne 0 ]]; then
    printf '%s\n' "$BIONIC_COLLISIONS" >&2
    echo "[arm64-qa] ERROR: Detected Bionic/system symbol collisions in .dynsym!" >&2
    exit 1
fi

STATIC_LIBS=(
    "${BUILD_DIR}/qemu_ndk_stubs.o"
    "${DEPS_ARM64}/ffmpeg/lib/libavformat.a"
    "${DEPS_ARM64}/ffmpeg/lib/libavcodec.a"
    "${DEPS_ARM64}/ffmpeg/lib/libswresample.a"
    "${DEPS_ARM64}/ffmpeg/lib/libswscale.a"
    "${DEPS_ARM64}/ffmpeg/lib/libavutil.a"
    "${DEPS_ARM64}/openal-soft/lib/libopenal.a"
    "${DEPS_ARM64}/openal-soft/lib/liboboe.a"
    "${DEPS_ARM64}/zlib-ng/lib/libz.a"
)

echo "=== [4/6] Running ARM64 tests/lifter_diff_test under qemu-aarch64 ==="
"$CC" "${C_FLAGS[@]}" -static \
    "${REPO_ROOT}/tests/lifter_diff_test.c" \
    -o "${BUILD_DIR}/lifter_diff_test_arm64" -lm -pthread
"$QEMU_AARCH64" "${BUILD_DIR}/lifter_diff_test_arm64"

echo "=== [5/6] Running 84-check ARM64 smoke_test under qemu-aarch64 ==="
"$CC" "${C_FLAGS[@]}" -c "${REPO_ROOT}/host_pc/smoke_test.c" -o "${BUILD_DIR}/smoke_test.o"
"$CXX" "${CXX_FLAGS[@]}" -static \
    -Wl,-u,gta4_wire_subsystem_hooks \
    "${BUILD_DIR}/smoke_test.o" \
    -Wl,--start-group \
    "${BUILD_DIR}/libgta4_runtime_arm64.a" \
    "${STATIC_LIBS[@]}" \
    -Wl,--end-group \
    -lm -pthread \
    -o "${BUILD_DIR}/smoke_test_arm64"

cd "$REPO_ROOT"
GTA4_HEADLESS_D3D9=1 ALSOFT_DRIVERS=null "$QEMU_AARCH64" "${BUILD_DIR}/smoke_test_arm64" "$GAME_DIR"

echo "=== [6/6] Running ARM64 gta4_host_arm64 PE boot check under qemu-aarch64 ==="
"$CC" "${C_FLAGS[@]}" -c "${REPO_ROOT}/host_pc/main.c" -o "${BUILD_DIR}/main.o"
"$CXX" "${CXX_FLAGS[@]}" -static -flto=thin -fuse-ld=lld -Wl,--thinlto-jobs=16 \
    -Wl,-u,gta4_wire_subsystem_hooks \
    "${BUILD_DIR}/main.o" \
    -Wl,--start-group \
    "$LIFTED_ARM64" \
    "${BUILD_DIR}/libgta4_runtime_arm64.a" \
    "${STATIC_LIBS[@]}" \
    -Wl,--end-group \
    -lm -pthread \
    -o "${BUILD_DIR}/gta4_host_arm64"

GTA4_HEADLESS_D3D9=1 ALSOFT_DRIVERS=null "$QEMU_AARCH64" "${BUILD_DIR}/gta4_host_arm64" --boot-verify-only --headless "$GAME_DIR"

echo "[arm64-qa] === ARM64 QEMU SUITE PASSED (0 Bionic collisions, lifter_diff OK, 84/84 smoke_test, boot verify OK) ==="
